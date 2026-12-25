// Lite Browser - a small dual-screen web browser for PortMaster / BananaOS (Anbernic RG DS / RG DS+).
// Top screen: the page.  Bottom (touch) screen: address bar, nav buttons and an on-screen keyboard.
// SDL2 (software drawn) + litehtml (HTML/CSS layout, NO JavaScript) + libcurl + stb_truetype/stb_image.
//
// Usage: litebrowser [--native] [--fullscreen] [url]
// Env:   BR_LAYOUT=side|stack  BR_SWAP=1 (swap which panel is top)  BR_IMAGES=0  BR_INSECURE=1
//        BR_CA=<cacert.pem>  BR_FONTDIR=<dir>  BR_GCDB=<gamecontrollerdb.txt>  BR_SWAP_AB=1
//        BR_HOME=<url>  BR_WINDOW=WxH (desktop testing)  BR_DEBUG=1  BR_SHOT=<file.bmp> (screenshot+exit)

#include <set>
#include <SDL2/SDL.h>
#include <curl/curl.h>
#include <litehtml.h>
#include <litehtml/el_text.h>
#include <quickjs.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <signal.h>
#include <sys/syscall.h>
#include <dirent.h>
#include <functional>
#include <numeric>
#include <climits>
#include <sys/stat.h>
#include <unordered_map>
#include <vector>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_PIC
#define STBI_NO_PNM
#include "stb_image.h"

using std::string;
using std::vector;

static bool g_debug = false;
#define LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); fflush(stderr); } while (0)
#define DBG(...) do { if (g_debug) LOG(__VA_ARGS__); } while (0)
static bool g_tlog = false;   // BR_TEST_LOG=1: extra one-line log events used by the test suite
#define TLOG(...) do { if (g_tlog) LOG(__VA_ARGS__); } while (0)

static string g_dir = ".";
static thread_local bool tl_worker = false;
static std::atomic<int> g_gen{0};          // current navigation generation (stale jobs abort)

// ----------------------------------------------------------------------------------------------
// framebuffer
// ----------------------------------------------------------------------------------------------
struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    bool has(int px, int py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};
static Rect isect(const Rect& a, const Rect& b) {
    int x0 = std::max(a.x, b.x), y0 = std::max(a.y, b.y);
    int x1 = std::min(a.x + a.w, b.x + b.w), y1 = std::min(a.y + a.h, b.y + b.h);
    return Rect{x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
}
static struct { int w = 0, h = 0; vector<uint32_t> px; Rect clip; } FB;

static inline void blendpx(uint32_t& d, int r, int g, int b, int a) {
    if (a <= 0) return;
    if (a >= 255) { d = 0xFF000000u | (r << 16) | (g << 8) | b; return; }
    int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
    dr += ((r - dr) * a + 127) / 255;
    dg += ((g - dg) * a + 127) / 255;
    db += ((b - db) * a + 127) / 255;
    d = 0xFF000000u | (dr << 16) | (dg << 8) | db;
}
static void fill_rect(Rect r, uint32_t rgb, int a = 255) {
    r = isect(r, FB.clip);
    int R = (rgb >> 16) & 255, G = (rgb >> 8) & 255, B = rgb & 255;
    for (int y = r.y; y < r.y + r.h; y++) {
        uint32_t* row = &FB.px[(size_t)y * FB.w];
        for (int x = r.x; x < r.x + r.w; x++) blendpx(row[x], R, G, B, a);
    }
}
static void fill_circle(int cx, int cy, int rad, uint32_t rgb, bool ring = false) {
    int R = (rgb >> 16) & 255, G = (rgb >> 8) & 255, B = rgb & 255;
    for (int y = -rad; y <= rad; y++)
        for (int x = -rad; x <= rad; x++) {
            int d2 = x * x + y * y;
            bool in = ring ? (d2 <= rad * rad && d2 >= (rad - 1) * (rad - 1)) : d2 <= rad * rad;
            int px = cx + x, py = cy + y;
            if (in && FB.clip.has(px, py)) blendpx(FB.px[(size_t)py * FB.w + px], R, G, B, 255);
        }
}
static inline uint32_t col(const litehtml::web_color& c) { return ((uint32_t)c.red << 16) | ((uint32_t)c.green << 8) | c.blue; }

// ----------------------------------------------------------------------------------------------
// fonts (stb_truetype)
// ----------------------------------------------------------------------------------------------
struct FontFile { vector<unsigned char> data; stbtt_fontinfo info; bool ok = false; };
static FontFile FF[6];  // sans, sans-bold, mono, mono-bold, serif, serif-bold
struct Font { int file; int px; float scale; int ascent, descent, xh; unsigned deco; };
struct Glyph { int w = 0, h = 0, xo = 0, yo = 0; float adv = 0; vector<uint8_t> bmp; };
static std::unordered_map<uint64_t, Glyph> GC;
static std::mutex GCmx;

static bool load_ff(int i, const string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    FF[i].data.resize(n);
    if (fread(FF[i].data.data(), 1, n, f) != (size_t)n) { fclose(f); return false; }
    fclose(f);
    FF[i].ok = stbtt_InitFont(&FF[i].info, FF[i].data.data(), stbtt_GetFontOffsetForIndex(FF[i].data.data(), 0)) != 0;
    return FF[i].ok;
}
static void load_fonts() {
    const char* env = getenv("BR_FONTDIR");
    vector<string> dirs;
    if (env) dirs.push_back(env);
    dirs.push_back(g_dir + "/fonts");
    dirs.push_back("/usr/share/fonts/truetype/dejavu");
    dirs.push_back("/usr/share/fonts/dejavu");
    dirs.push_back("/usr/share/fonts/TTF");
    const char* names[6] = {"DejaVuSans.ttf", "DejaVuSans-Bold.ttf", "DejaVuSansMono.ttf", "DejaVuSansMono-Bold.ttf", "DejaVuSerif.ttf", "DejaVuSerif-Bold.ttf"};
    for (int i = 0; i < 6; i++)
        for (auto& d : dirs)
            if (load_ff(i, d + "/" + names[i])) { LOG("font %s from %s", names[i], d.c_str()); break; }
    if (!FF[0].ok) { LOG("FATAL: no font found (put DejaVuSans.ttf into fonts/)"); exit(1); }
}
static Font* make_font(bool mono, bool bold, int px, unsigned deco, bool serif = false) {
    int file = (mono ? 2 : serif ? 4 : 0) + (bold ? 1 : 0);
    if (!FF[file].ok) file = (bold && FF[1].ok) ? 1 : 0;
    if (px < 6) px = 6;
    Font* f = new Font();
    f->file = file; f->px = px; f->deco = deco;
    stbtt_fontinfo* in = &FF[file].info;
    f->scale = stbtt_ScaleForMappingEmToPixels(in, (float)px);
    int a, d, lg; stbtt_GetFontVMetrics(in, &a, &d, &lg);
    f->ascent = (int)ceilf(a * f->scale);
    f->descent = (int)ceilf(-d * f->scale);
    int x0, y0, x1, y1;
    stbtt_GetCodepointBox(in, 'x', &x0, &y0, &x1, &y1);
    f->xh = (int)(y1 * f->scale);
    return f;
}
static Font* ui_font(int px, bool bold = false) {
    static std::map<int, Font*> m;
    int k = px * 2 + (bold ? 1 : 0);
    auto it = m.find(k);
    if (it != m.end()) return it->second;
    return m[k] = make_font(false, bold, px, 0);
}
static const Glyph& glyph(const Font* f, uint32_t cp) {
    if (cp == 0xA0) cp = ' ';
    uint64_t key = ((uint64_t)f->file << 56) | ((uint64_t)f->px << 32) | cp;
    std::lock_guard<std::mutex> lk(GCmx);
    auto it = GC.find(key);
    if (it != GC.end()) return it->second;
    Glyph& g = GC[key];
    stbtt_fontinfo* in = &FF[f->file].info;
    int adv, lsb; stbtt_GetCodepointHMetrics(in, (int)cp, &adv, &lsb);
    g.adv = adv * f->scale;
    int x0, y0, x1, y1;
    stbtt_GetCodepointBitmapBox(in, (int)cp, f->scale, f->scale, &x0, &y0, &x1, &y1);
    g.w = x1 - x0; g.h = y1 - y0; g.xo = x0; g.yo = y0;
    if (g.w > 0 && g.h > 0 && g.w < 512 && g.h < 512) {
        g.bmp.resize((size_t)g.w * g.h);
        stbtt_MakeCodepointBitmap(in, g.bmp.data(), g.w, g.h, g.w, f->scale, f->scale, (int)cp);
    } else { g.w = g.h = 0; }
    return g;
}
static uint32_t next_cp(const char*& s) {
    unsigned char c = (unsigned char)*s++;
    if (c < 0x80) return c;
    int n = (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : 0;
    if (!n) return 0xFFFD;
    uint32_t cp = c & (0x3F >> n);
    for (int i = 0; i < n; i++) {
        if ((*s & 0xC0) != 0x80) return 0xFFFD;
        cp = (cp << 6) | (*s++ & 0x3F);
    }
    return cp;
}
static float text_w(const Font* f, const char* s) {
    float w = 0;
    while (*s) { uint32_t cp = next_cp(s); if (cp == 0x200B || cp == 0xFEFF) continue; w += glyph(f, cp).adv; }
    return w;
}
static void draw_str(const Font* f, const char* s, int x, int baseline, uint32_t rgb, int alpha = 255) {
    float pen = (float)x;
    int R = (rgb >> 16) & 255, G = (rgb >> 8) & 255, B = rgb & 255;
    while (*s) {
        uint32_t cp = next_cp(s);
        if (cp == 0x200B || cp == 0xFEFF) continue;
        const Glyph& g = glyph(f, cp);
        int gx = (int)lroundf(pen) + g.xo, gy = baseline + g.yo;
        for (int yy = 0; yy < g.h; yy++) {
            int py = gy + yy;
            if (py < FB.clip.y || py >= FB.clip.y + FB.clip.h) continue;
            for (int xx = 0; xx < g.w; xx++) {
                int px = gx + xx;
                if (px < FB.clip.x || px >= FB.clip.x + FB.clip.w) continue;
                int a = g.bmp[(size_t)yy * g.w + xx];
                if (a) blendpx(FB.px[(size_t)py * FB.w + px], R, G, B, a * alpha / 255);
            }
        }
        pen += g.adv;
    }
}

// ----------------------------------------------------------------------------------------------
// networking
// ----------------------------------------------------------------------------------------------
static string g_cainfo, g_cookie_path, g_ua = "Mozilla/5.0 (X11; Linux aarch64; rv:109.0) Gecko/20100101 LiteBrowser/0.1";
static bool g_cookies_on = true;
static vector<std::pair<int, int>> g_items;   // (top, bottom) of text lines and images in document coordinates, for page breaks
static bool g_collect = false;
struct Settings {
    bool images = true, css = false, cookies = true, book_cw = false;
    int maxkb = 8192;   // page size limit (main document)
    int zoom = 100;     // percent
    bool safe_layout = true;   // turn flex/grid into plain blocks (litehtml's flex layout can hang on big sites)
    int timeout_s = 60;        // give a page this long to load before stopping it
    bool probe = true;         // try big pages in a throwaway child process first
    bool js = false;           // experimental JavaScript
    uint32_t light_bg = 0xffffff, light_fg = 0x222222;   // page colors used when page styles are off (Light mode)
};
static Settings g_set;
static string hex_color(uint32_t c) { char b[16]; snprintf(b, sizeof b, "#%06x", (unsigned)(c & 0xffffffu)); return b; }
static uint32_t blend_color(uint32_t a, uint32_t b, int pb) {
    auto mix = [&](uint32_t x, uint32_t y) { return (x * (100 - pb) + y * pb) / 100; };
    return (mix((a >> 16) & 255, (b >> 16) & 255) << 16) | (mix((a >> 8) & 255, (b >> 8) & 255) << 8) | mix(a & 255, b & 255);
}
static bool parse_color(const string& s, uint32_t& out) {
    string v = s;
    if (v.rfind("%23", 0) == 0) v = v.substr(3);
    if (!v.empty() && v[0] == '#') v.erase(v.begin());
    if (v.size() == 3) { string e; for (char c : v) { if (!isxdigit((unsigned char)c)) return false; e += c; e += c; } v = e; }
    if (v.size() != 6) return false;
    for (char c : v) if (!isxdigit((unsigned char)c)) return false;
    out = (uint32_t)strtol(v.c_str(), nullptr, 16);
    return true;
}
static uint32_t light_link_color() {
    uint32_t c = g_set.light_bg;
    int lum = 2126 * (int)((c >> 16) & 255) + 7152 * (int)((c >> 8) & 255) + 722 * (int)(c & 255);
    return lum > 140000 ? 0x0645ad : 0x7aa2ff;
}
static std::atomic<long long> g_bytes_total{0}, g_job_bytes{0};   // bytes actually transferred
static thread_local bool tl_truncated = false;                    // last http_get stopped at the size limit

// --- keep a runaway page from hanging the device -------------------------------------------------
struct JobAbort { string kind; };            // "" = superseded by a newer navigation, "time", "memory"
static std::atomic<int> g_pct{0};            // loading progress, 0..100
static std::atomic<long long> g_deadline_ms{0};
static std::atomic<int> g_job_gen{0};
static size_t g_mem_soft_kb = 400 * 1024;    // a job whose process RSS passes this is stopped
static long long now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static size_t rss_kb() {
    FILE* f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    long a = 0, b = 0;
    if (fscanf(f, "%ld %ld", &a, &b) != 2) b = 0;
    fclose(f);
    return (size_t)b * (size_t)(sysconf(_SC_PAGESIZE) / 1024);
}
static std::atomic<bool> g_guard_off{false};   // while an error page is being built
static void guard_check() {                  // called from the loader thread at points litehtml gives us control
    if (!tl_worker || g_guard_off.load()) return;
    if (g_job_gen.load() != g_gen.load()) throw JobAbort{""};
    long long d = g_deadline_ms.load();
    if (d && now_ms() > d) throw JobAbort{"time"};
    if (rss_kb() > g_mem_soft_kb) throw JobAbort{"memory"};
}
static void guard_tick() { static thread_local unsigned n = 0; if ((++n & 1023) == 0) guard_check(); }
static void set_pct(int p) { if (p > g_pct.load()) g_pct = std::min(100, p); }
struct ProgCtx { int gen; bool report; };
static bool g_in_probe = false;   // true inside the throwaway child process: no network, results are discarded
static string lower(string s);

// litehtml's flexbox/grid layout can take effectively forever on real-world pages (GitHub, most modern sites) and a
// phone-sized screen reads better as one column anyway, so flex/grid containers become plain blocks.
// --- downloads: streamed to BR_DOWNLOAD_DIR (default litebrowser/downloads) ---
static string downloads_dir() { const char* e = getenv("BR_DOWNLOAD_DIR"); return (e && *e) ? string(e) : g_dir + "/downloads"; }
static void ensure_downloads_dir() { mkdir(downloads_dir().c_str(), 0755); }
static int hexv(char c) { return c >= '0' && c <= '9' ? c - 48 : c >= 'a' && c <= 'f' ? c - 87 : c >= 'A' && c <= 'F' ? c - 55 : -1; }
static string dl_decode(const string& s) { string o; for (size_t i = 0; i < s.size(); i++) { int a = s[i] == '%' && i + 2 < s.size() ? hexv(s[i + 1]) : -1, b = a >= 0 ? hexv(s[i + 2]) : -1; if (a >= 0 && b >= 0) { o += (char)(a * 16 + b); i += 2; } else o += s[i]; } return o; }
static string sanitize_filename(string n) { for (auto& c : n) { unsigned char u = (unsigned char)c; if (u < 32 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_'; } while (!n.empty() && (n.front() == '.' || n.front() == ' ')) n.erase(n.begin()); while (!n.empty() && (n.back() == '.' || n.back() == ' ')) n.pop_back(); if (n.empty()) n = "download"; return n.size() > 180 ? n.substr(0, 180) : n; }
static string ext_for_ctype(const string& ct) { string c = lower(ct); if (c.find("zip") != string::npos) return ".zip"; if (c.find("gzip") != string::npos) return ".gz"; if (c.find("pdf") != string::npos) return ".pdf"; if (c.find("json") != string::npos) return ".json"; if (c.find("html") != string::npos) return ".html"; if (c.rfind("text/", 0) == 0) return ".txt"; return ".bin"; }
static string filename_from_url(const string& url, const string& ct = "") { string u = url.substr(0, url.find_first_of("?#")); size_t p = u.find_last_of('/'); string n = sanitize_filename(dl_decode(p == string::npos ? u : u.substr(p + 1))); if (n.find('.') == string::npos && !ct.empty()) n += ext_for_ctype(ct); return n; }
static bool is_download_url(const string& url) { string u = lower(url); size_t q = u.find_first_of("?#"); if (q != string::npos) u.erase(q); if (u.find("/releases/download/") != string::npos || u.find("/archive/") != string::npos) return true; static const char* E[] = {".zip", ".tar", ".gz", ".tgz", ".bz2", ".xz", ".7z", ".deb", ".rpm", ".apk", ".dmg", ".iso", ".img", ".bin", ".exe", ".msi", ".pdf", ".epub", ".mp3", ".mp4", ".mov", ".mkv", ".webm", ".wav", ".ogg", ".docx", ".xlsx", ".pptx"}; for (auto* e : E) { size_t L = strlen(e); if (u.size() >= L && u.compare(u.size() - L, L, e) == 0) return true; } return false; }
static bool downloadable_ctype(const string& ct) { string c = lower(ct); size_t s = c.find(';'); if (s != string::npos) c.erase(s); while (!c.empty() && isspace((unsigned char)c.front())) c.erase(c.begin()); if (c.empty() || c.find("html") != string::npos || c.rfind("text/", 0) == 0 || c.find("json") != string::npos || c.rfind("image/", 0) == 0) return false; return c.rfind("application/", 0) == 0 || c.rfind("audio/", 0) == 0 || c.rfind("video/", 0) == 0; }
static std::atomic<bool> g_dl_active{false};
static std::mutex g_dl_mx;
static string g_dl_msg;
static size_t dl_wcb(char* p, size_t s, size_t n, void* u) { size_t k = s * n; FILE* f = (FILE*)u; return (k == 0 || fwrite(p, 1, k, f) == k) ? k : 0; }
static string trim_token(string s) { while (!s.empty() && (isspace((unsigned char)s.front()) || s.front() == ';')) s.erase(s.begin()); while (!s.empty() && (isspace((unsigned char)s.back()) || s.back() == ';' || s.back() == '\r' || s.back() == '\n')) s.pop_back(); return s; }
static string disposition_filename(const string& hdr) {
    string low = lower(hdr);
    size_t p = low.find("filename*=");
    if (p != string::npos) {
        string v = trim_token(hdr.substr(p + 10));
        size_t q1 = v.find('\''), q2 = q1 == string::npos ? string::npos : v.find('\'', q1 + 1);
        if (q2 != string::npos) v = v.substr(q2 + 1);
        size_t e = v.find_first_of(" \t;"); if (e != string::npos) v.erase(e);
        return sanitize_filename(dl_decode(trim_token(v)));
    }
    p = low.find("filename=");
    if (p == string::npos) return "";
    string v = trim_token(hdr.substr(p + 9));
    if (!v.empty() && v.front() == '"') { size_t e = v.find('"', 1); v = e == string::npos ? v.substr(1) : v.substr(1, e - 1); }
    else { size_t e = v.find(';'); if (e != string::npos) v.erase(e); }
    return sanitize_filename(dl_decode(trim_token(v)));
}
static size_t dl_hcb(char* ptr, size_t sz, size_t nm, void* u) {
    size_t k = sz * nm; string line(ptr, k);
    if (lower(line).rfind("content-disposition:", 0) == 0) { string fn = disposition_filename(line); if (!fn.empty()) *(string*)u = fn; }
    return k;
}
static string pick_download_name(const string& url, const string& eff, const string& ct, const string& disp) {
    string n = !disp.empty() ? sanitize_filename(disp) : filename_from_url(url);
    if (n.find('.') == string::npos) { string e = filename_from_url(eff); if (e.find('.') != string::npos) n = e; }
    if (n.find('.') == string::npos && !ct.empty()) n += ext_for_ctype(ct);
    return n;
}
static void download_thread(string url) {
    ensure_downloads_dir();
    string part = downloads_dir() + "/" + filename_from_url(url) + ".part";
    FILE* f = fopen(part.c_str(), "wb");
    CURLcode rc = CURLE_FAILED_INIT; long code = 0; string ct, eff = url, disp;
    if (f) {
        if (CURL* c = curl_easy_init()) {
            curl_easy_setopt(c, CURLOPT_URL, url.c_str()); curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L); curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
            curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS | CURLPROTO_FILE)); curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
            curl_easy_setopt(c, CURLOPT_USERAGENT, g_ua.c_str()); curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, ""); curl_easy_setopt(c, CURLOPT_TIMEOUT, 600L); curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L); curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, dl_wcb); curl_easy_setopt(c, CURLOPT_WRITEDATA, f); curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, dl_hcb); curl_easy_setopt(c, CURLOPT_HEADERDATA, &disp);
            if (!g_cainfo.empty()) curl_easy_setopt(c, CURLOPT_CAINFO, g_cainfo.c_str());
            if (getenv("BR_INSECURE") && atoi(getenv("BR_INSECURE"))) { curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L); }
            if (g_cookies_on && !g_cookie_path.empty()) curl_easy_setopt(c, CURLOPT_COOKIEFILE, g_cookie_path.c_str());
            rc = curl_easy_perform(c);
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
            char* x = nullptr; curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &x); if (x) ct = x;
            curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &x); if (x) eff = x;
            curl_easy_cleanup(c);
        }
        fclose(f);
    }
    bool ok = f && rc == CURLE_OK && (code == 0 || code < 400);
    string dest;
    if (ok) { dest = downloads_dir() + "/" + pick_download_name(url, eff, ct, disp); ok = rename(part.c_str(), dest.c_str()) == 0; } else remove(part.c_str());
    { std::lock_guard<std::mutex> lk(g_dl_mx); g_dl_msg = ok ? "Downloaded " + filename_from_url(dest) : "Download failed"; }
    g_dl_active = false;
}
static bool start_download(const string& url) {
    string l = lower(url);
    if (!(l.rfind("http://", 0) == 0 || l.rfind("https://", 0) == 0 || l.rfind("file://", 0) == 0)) return false;
    if (g_dl_active.exchange(true)) return false;
    ensure_downloads_dir();
    try { std::thread(download_thread, url).detach(); } catch (...) { g_dl_active = false; return false; }
    return true;
}
static string download_message() { std::lock_guard<std::mutex> lk(g_dl_mx); return g_dl_msg; }
static string defang_layout(const string& s) {
    static const struct { const char* v; const char* rep; } M[] = {{"inline-flex", "inline-block"}, {"inline-grid", "inline-block"},
        {"-webkit-inline-box", "inline-block"}, {"-webkit-inline-flex", "inline-block"}, {"-webkit-box", "block"}, {"-webkit-flex", "block"}, {"-ms-flexbox", "block"}, {"flex", "block"}, {"grid", "block"}, {"contents", "block"}, {"flow-root", "block"}};
    string out; out.reserve(s.size());
    size_t i = 0, n = s.size();
    while (i < n) {
        size_t j = i; bool found = false;
        for (; j + 7 <= n; j++) { char c = s[j]; if ((c == 'd' || c == 'D') && strncasecmp(&s[j], "display", 7) == 0) { found = true; break; } }
        if (!found) { out.append(s, i, n - i); break; }
        out.append(s, i, j - i);
        size_t k = j + 7;
        while (k < n && isspace((unsigned char)s[k])) k++;
        bool done = false;
        if (k < n && s[k] == ':') {
            k++;
            while (k < n && isspace((unsigned char)s[k])) k++;
            for (auto& e : M) {
                size_t L = strlen(e.v);
                if (k + L <= n && strncasecmp(&s[k], e.v, L) == 0 && (k + L == n || !(isalnum((unsigned char)s[k + L]) || s[k + L] == '-'))) {
                    out.append(s, j, k - j); out += e.rep; i = k + L; done = true; break;
                }
            }
        }
        if (!done) { out.append(s, j, 7); i = j + 7; }
    }
    return out;
}
static bool tag_at(const string& s, size_t lt, const char* tag) {   // is there "<tag" followed by a delimiter at s[lt]?
    size_t L = strlen(tag);
    if (lt + 1 + L > s.size() || strncasecmp(&s[lt + 1], tag, L) != 0) return false;
    if (lt + 1 + L == s.size()) return true;
    unsigned char c = (unsigned char)s[lt + 1 + L];
    return !(isalnum(c) || c == '-');
}
// <script> blocks (megabytes of JSON on modern sites) and inline <svg> icons do nothing for us: drop them before parsing.
static string strip_bloat(const string& s) {
    string out; out.reserve(s.size());
    size_t i = 0, n = s.size();
    while (i < n) {
        size_t lt = s.find('<', i);
        if (lt == string::npos) { out.append(s, i, n - i); break; }
        out.append(s, i, lt - i);
        if (tag_at(s, lt, "script")) {
            size_t p = lt + 1, e = string::npos;
            while (p < n) { size_t nx = s.find('<', p); if (nx == string::npos) break; if (nx + 8 <= n && strncasecmp(&s[nx], "</script", 8) == 0) { e = nx; break; } p = nx + 1; }
            if (e != string::npos) { size_t g = s.find('>', e); i = g == string::npos ? n : g + 1; continue; }
        } else if (!g_set.css && tag_at(s, lt, "style")) {
            size_t p = lt + 1, e = string::npos;
            while (p < n) { size_t nx = s.find('<', p); if (nx == string::npos) break; if (nx + 7 <= n && strncasecmp(&s[nx], "</style", 7) == 0) { e = nx; break; } p = nx + 1; }
            if (e != string::npos) { size_t g = s.find('>', e); i = g == string::npos ? n : g + 1; continue; }
        } else if (tag_at(s, lt, "svg")) {
            size_t p = lt; int depth = 0; bool closed = false;
            while (p < n) {
                size_t nx = s.find('<', p);
                if (nx == string::npos) break;
                if (tag_at(s, nx, "svg")) depth++;
                else if (nx + 5 <= n && strncasecmp(&s[nx], "</svg", 5) == 0) { if (--depth == 0) { size_t g = s.find('>', nx); p = g == string::npos ? n : g + 1; closed = true; break; } }
                p = nx + 1;
            }
            if (closed) { i = p; continue; }
        }
        out.push_back('<'); i = lt + 1;
    }
    return out;
}
static size_t count_tags(const string& s, const char* tag, const char* must_contain = nullptr) {
    size_t c = 0, p = 0;
    while ((p = s.find('<', p)) != string::npos) {
        if (tag_at(s, p, tag)) {
            if (!must_contain) c++;
            else { size_t e = s.find('>', p); string t = lower(s.substr(p, e == string::npos ? 0 : e - p)); if (t.find(must_contain) != string::npos) c++; }
        }
        p++;
    }
    return c;
}
static CURL* g_curl = nullptr;   // one reused handle (worker thread only): keeps connections and the cookie jar alive
static bool g_insecure = false;

static string resolve_url(const string& base, const string& rel) {
    if (rel.empty()) return base;
    CURLU* h = curl_url();
    string out;
    bool ok = true;
    if (!base.empty()) ok = curl_url_set(h, CURLUPART_URL, base.c_str(), CURLU_NON_SUPPORT_SCHEME) == CURLUE_OK;
    if (ok && curl_url_set(h, CURLUPART_URL, rel.c_str(), CURLU_NON_SUPPORT_SCHEME | CURLU_URLENCODE) == CURLUE_OK) {
        char* p = nullptr;
        if (curl_url_get(h, CURLUPART_URL, &p, 0) == CURLUE_OK && p) { out = p; curl_free(p); }
    }
    curl_url_cleanup(h);
    return out.empty() ? rel : out;
}

struct Buf { string d; size_t cap; bool trunc = false; };
static size_t wcb(char* p, size_t s, size_t n, void* u) {
    Buf* b = (Buf*)u; size_t k = s * n;
    if (b->d.size() + k > b->cap) { b->d.append(p, b->cap > b->d.size() ? b->cap - b->d.size() : 0); b->trunc = true; return 0; }
    b->d.append(p, k);
    return k;
}
static int progcb(void* u, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    ProgCtx* p = (ProgCtx*)u;
    if (g_gen.load() != p->gen) return 1;
    long long d = g_deadline_ms.load();
    if (d && now_ms() > d) return 1;
    if (p->report)   // the page itself: 2..20 %
        set_pct(2 + (int)(dltotal > 0 ? 18.0 * dlnow / dltotal : 16.0 * dlnow / (dlnow + 300000.0)));
    return 0;
}
static bool http_get(const string& url, string& out, string* final_url, string* ctype, size_t cap, int timeout,
                     int gen, string* err = nullptr, const string* post = nullptr, const string* post_ct = nullptr, long* status_out = nullptr, const char* accept = nullptr) {
    if (!g_curl) g_curl = curl_easy_init();
    CURL* c = g_curl;
    if (!c) return false;
    curl_easy_reset(c);   // keeps cookies, connections, DNS and TLS session caches
    Buf b{string(), cap};
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS | CURLPROTO_FILE));
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(c, CURLOPT_USERAGENT, g_ua.c_str());
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_TIMEOUT, (long)timeout);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, wcb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, progcb);
    ProgCtx pc{gen, final_url != nullptr};
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &pc);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    if (!g_cainfo.empty()) curl_easy_setopt(c, CURLOPT_CAINFO, g_cainfo.c_str());
    if (g_insecure) { curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L); }
    if (g_cookies_on && !g_cookie_path.empty()) {
        static bool loaded = false;
        curl_easy_setopt(c, CURLOPT_COOKIEFILE, loaded ? "" : g_cookie_path.c_str());   // "" = enable engine, keep what is in memory
        loaded = true;
        curl_easy_setopt(c, CURLOPT_COOKIEJAR, g_cookie_path.c_str());
    }
    struct curl_slist* hl = nullptr;
    if (!g_set.images || !g_set.css) hl = curl_slist_append(hl, "Save-Data: on");
    if (accept) hl = curl_slist_append(hl, (string("Accept: ") + accept).c_str());
    if (post && post_ct && !post_ct->empty()) {
        hl = curl_slist_append(hl, ("Content-Type: " + *post_ct).c_str());
    }
    if (hl) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hl);
    if (post) {
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)post->size());
        curl_easy_setopt(c, CURLOPT_COPYPOSTFIELDS, post->c_str());
    }
    CURLcode rc = curl_easy_perform(c);
    if (hl) curl_slist_free_all(hl);
    tl_truncated = false;
    if (rc == CURLE_WRITE_ERROR && b.trunc) { tl_truncated = true; rc = CURLE_OK; }   // hit the size limit: keep what we have
    { curl_off_t dl = 0; curl_easy_getinfo(c, CURLINFO_SIZE_DOWNLOAD_T, &dl); g_bytes_total += dl; g_job_bytes += dl; }
    if (final_url && g_cookies_on && !g_cookie_path.empty()) curl_easy_setopt(c, CURLOPT_COOKIELIST, "FLUSH");   // persist cookies after page loads
    long code = 0; char* ct = nullptr; char* eff = nullptr;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    if (status_out) *status_out = code;
    curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &ct);
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
    if (final_url && eff) *final_url = eff;
    if (ctype) *ctype = ct ? ct : "";
    bool ok = rc == CURLE_OK && (code == 0 || code < 400);
    if (!ok && err) {
        if (rc != CURLE_OK) *err = curl_easy_strerror(rc);
        else *err = "HTTP " + std::to_string(code);
        if (rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_SSL_CACERT_BADFILE)
            *err += " (check the device clock, or set BR_INSECURE=1 / BR_CA=cacert.pem)";
    }
    // keep the body of an HTTP error page so it can be shown
    if (!ok && rc == CURLE_OK) out = b.d;
    else if (ok) out = std::move(b.d);
    return ok;
}

// ----------------------------------------------------------------------------------------------
// images
// ----------------------------------------------------------------------------------------------
struct Img { int w = 0, h = 0, ow = 0, oh = 0; vector<uint32_t> px; };  // w,h stored; ow,oh intrinsic

static std::shared_ptr<Img> decode_image(const string& data) {
    int w, h, n;
    if (!stbi_info_from_memory((const unsigned char*)data.data(), (int)data.size(), &w, &h, &n)) return nullptr;
    if (w <= 0 || h <= 0 || (long long)w * h > 6000000LL) return nullptr;   // refuse huge images: decoding one can need 50+ MB
    unsigned char* p = stbi_load_from_memory((const unsigned char*)data.data(), (int)data.size(), &w, &h, &n, 4);
    if (!p) return nullptr;
    auto im = std::make_shared<Img>();
    im->ow = w; im->oh = h;
    int f = std::max((w + 999) / 1000, (h + 999) / 1000);
    if (f < 1) f = 1;
    im->w = w / f; im->h = h / f;
    if (im->w < 1) im->w = 1;
    if (im->h < 1) im->h = 1;
    im->px.resize((size_t)im->w * im->h);
    for (int y = 0; y < im->h; y++)
        for (int x = 0; x < im->w; x++) {
            int r = 0, g = 0, b = 0, a = 0, cnt = 0;
            for (int yy = 0; yy < f; yy++)
                for (int xx = 0; xx < f; xx++) {
                    int sx = x * f + xx, sy = y * f + yy;
                    if (sx >= w || sy >= h) continue;
                    const unsigned char* q = p + ((size_t)sy * w + sx) * 4;
                    r += q[0]; g += q[1]; b += q[2]; a += q[3]; cnt++;
                }
            if (!cnt) cnt = 1;
            im->px[(size_t)y * im->w + x] = ((uint32_t)(a / cnt) << 24) | ((uint32_t)(r / cnt) << 16) | ((uint32_t)(g / cnt) << 8) | (b / cnt);
        }
    stbi_image_free(p);
    return im;
}

// ----------------------------------------------------------------------------------------------
// litehtml container
// ----------------------------------------------------------------------------------------------
static std::mutex g_status_mx;
static string g_status;
static void set_status(const string& s) { std::lock_guard<std::mutex> lk(g_status_mx); g_status = s; }
static string get_status() { std::lock_guard<std::mutex> lk(g_status_mx); return g_status; }
static string loading_text() { string d = get_status(); return "Loading " + std::to_string(g_pct.load()) + "%" + (d.empty() ? "" : "  -  " + d); }

// An <a> element that can report where its (possibly multi-line) boxes ended up after layout.
#include <litehtml/render_item.h>
#include <litehtml/el_anchor.h>
class LinkEl : public litehtml::el_anchor {
public:
    explicit LinkEl(const std::shared_ptr<litehtml::document>& d) : litehtml::el_anchor(d) {}
    vector<Rect> boxes() const {
        vector<Rect> out;
        for (auto& w : m_renders) {
            auto ri = w.lock();
            if (!ri) continue;
            litehtml::position::vector bx;
            ri->get_inline_boxes(bx);
            litehtml::position off(0, 0, 0, 0);
            if (ri->parent()) off = ri->parent()->get_placement();
            if (bx.empty()) {            // block-level <a>: use its own placement
                litehtml::position p = ri->get_placement();
                if (p.width > 0 && p.height > 0) out.push_back({p.x, p.y, p.width, p.height});
            }
            for (auto& b : bx) out.push_back({b.x + off.x, b.y + off.y, b.width, b.height});
        }
        return out;
    }
};

// <input>: submit/button inputs get their label as a text child so litehtml sizes and draws them;
// text inputs are sized by CSS and get their text/caret drawn by us (see draw_top).
class InputEl : public litehtml::html_tag {
public:
    explicit InputEl(const std::shared_ptr<litehtml::document>& d) : litehtml::html_tag(d) {}
    void parse_attributes() override {
        litehtml::html_tag::parse_attributes();
        const char* tp = get_attr("type");
        string t = tp ? tp : "text";
        for (auto& c : t) c = (char)tolower((unsigned char)c);
        if (t == "submit" || t == "button" || t == "reset") {
            const char* v = get_attr("value");
            string label = (v && *v) ? v : (t == "submit" ? "Submit" : t == "reset" ? "Reset" : "");
            if (!label.empty()) appendChild(std::make_shared<litehtml::el_text>(label.c_str(), get_document()));
        }
    }
};

class TextareaEl : public litehtml::html_tag {
public:
    string initial;
    explicit TextareaEl(const std::shared_ptr<litehtml::document>& d) : litehtml::html_tag(d) {}
    void parse_attributes() override {
        litehtml::html_tag::parse_attributes();
        initial.clear();
        for (auto& ch : m_children) { string t; ch->get_text(t); initial += t; }
        m_children.clear();
    }
};

class Container : public litehtml::document_container {
public:
    int font_px = 16, pw = 1024, ph = 768;
    double scale = 1.25;      // text/image zoom (device scale x user zoom)
    bool css_enabled = true;
    bool force_serif = false;   // book mode: set the text in a serif face
    bool images_enabled = true;
    string load_base, disp_base, load_title;
    int job_gen = 0;
    std::chrono::steady_clock::time_point img_deadline;
    int img_count = 0;
    int css_total = 0, css_done = 0, img_total = 0, img_done = 0, css_files = 0, css_skipped = 0;
    size_t job_css_bytes = 0, job_img_bytes = 0;
    static constexpr int CSS_MAX_FILES = 24, IMG_MAX = 40;
    static constexpr size_t CSS_MAX_BYTES = 1536 * 1024, IMG_MAX_BYTES = 24u << 20;
    std::vector<Rect> clips;
    void reset_job_counts() { css_total = css_done = img_total = img_done = css_files = css_skipped = 0; job_css_bytes = job_img_bytes = 0; img_count = 0; }
    void progress_update() {   // 20..80 % while styles and images arrive
        int tot = css_total + img_total, done = css_done + img_done;
        if (tot <= 0) return;
        set_pct(std::min(80, 20 + (int)(60.0 * std::min(done, tot) / tot)));
        string d;
        if (css_total) d += "styles " + std::to_string(std::min(css_done, css_total)) + "/" + std::to_string(css_total);
        if (img_total) { if (!d.empty()) d += ", "; d += "images " + std::to_string(std::min(img_done, img_total)) + "/" + std::to_string(img_total); }
        set_status(d);
    }
    void drop_caches() { std::lock_guard<std::mutex> lk(img_mx); images.clear(); img_bytes = 0; css_cache.clear(); css_bytes = 0; }

    string& base_for_thread() { return tl_worker ? load_base : disp_base; }
    string key_for(const char* src, const char* baseurl) {
        string base = (baseurl && *baseurl) ? string(baseurl) : base_for_thread();
        return resolve_url(base, src ? src : "");
    }
    static bool unsupported_image_url(const string& key) {   // stb_image can't read these: don't spend time or data fetching them
        string p = key; size_t q = p.find_first_of("?#"); if (q != string::npos) p.erase(q);
        size_t d = p.find_last_of('.'); if (d == string::npos) return false;
        string e = lower(p.substr(d));
        return e == ".svg" || e == ".svgz" || e == ".webp" || e == ".avif" || e == ".ico" || e == ".heic";
    }
    void ensure_image(const string& key) {
        {
            std::lock_guard<std::mutex> lk(img_mx);
            if (images.count(key)) return;
        }
        if (!images_enabled || !tl_worker || g_in_probe) return;
        guard_check();
        auto done = [&]() { img_done++; progress_update(); };
        if (img_count >= IMG_MAX || std::chrono::steady_clock::now() > img_deadline || job_img_bytes >= IMG_MAX_BYTES) { done(); return; }
        if (unsupported_image_url(key)) { std::lock_guard<std::mutex> lk(img_mx); images[key] = nullptr; done(); return; }
        img_count++;
        string data;
        std::shared_ptr<Img> im;
        if (http_get(key, data, nullptr, nullptr, 3u << 20, 10, job_gen, nullptr, nullptr, nullptr, nullptr, "image/png,image/jpeg,image/gif,image/bmp;q=0.9,*/*;q=0.1")) im = decode_image(data);
        std::lock_guard<std::mutex> lk(img_mx);
        if (img_bytes > (32u << 20)) { images.clear(); img_bytes = 0; }
        if (im) { img_bytes += im->px.size() * 4; job_img_bytes += im->px.size() * 4; }
        images[key] = im;
        done();
    }
    std::shared_ptr<Img> find_image(const string& key) {
        if (!images_enabled) return nullptr;
        std::lock_guard<std::mutex> lk(img_mx);
        auto it = images.find(key);
        return it == images.end() ? nullptr : it->second;
    }

    // --- litehtml interface ---
    litehtml::uint_ptr create_font(const char* face, int size, int weight, litehtml::font_style italic,
                                   unsigned int deco, litehtml::font_metrics* fm) override {
        string fn = face ? face : "";
        for (auto& ch : fn) ch = (char)tolower((unsigned char)ch);
        bool mono = fn.find("mono") != string::npos || fn.find("courier") != string::npos || fn.find("consol") != string::npos;
        bool serif = force_serif || ((fn.find("serif") != string::npos && fn.find("sans") == string::npos) || fn.find("times") != string::npos ||
                                     fn.find("georgia") != string::npos || fn.find("garamond") != string::npos || fn.find("palatino") != string::npos ||
                                     fn.find("cambria") != string::npos || fn.find("book") != string::npos);
        Font* f = make_font(mono, weight >= 600, (int)lround(size * scale), deco, serif && !mono);
        if (fm) {
            fm->ascent = f->ascent; fm->descent = f->descent; fm->height = f->ascent + f->descent;
            fm->x_height = f->xh; fm->draw_spaces = (italic == litehtml::font_style_italic) || deco;
        }
        return (litehtml::uint_ptr)f;
    }
    void delete_font(litehtml::uint_ptr h) override { delete (Font*)h; }
    int text_width(const char* text, litehtml::uint_ptr h) override { guard_tick(); return (int)ceilf(text_w((Font*)h, text)); }
    void draw_text(litehtml::uint_ptr, const char* text, litehtml::uint_ptr h, litehtml::web_color color,
                   const litehtml::position& pos) override {
        Font* f = (Font*)h;
        if (g_collect) g_items.push_back({pos.y, pos.y + pos.height});
        int base = pos.y + f->ascent;
        draw_str(f, text, pos.x, base, col(color), color.alpha);
        if (f->deco) {
            int w = (int)ceilf(text_w(f, text)), t = std::max(1, f->px / 14);
            if (f->deco & litehtml::font_decoration_underline) fill_rect({pos.x, base + 1 + t / 2, w, t}, col(color), color.alpha);
            if (f->deco & litehtml::font_decoration_linethrough) fill_rect({pos.x, base - f->xh / 2, w, t}, col(color), color.alpha);
            if (f->deco & litehtml::font_decoration_overline) fill_rect({pos.x, pos.y, w, t}, col(color), color.alpha);
        }
    }
    int pt_to_px(int pt) const override { return (int)lround(pt * 96.0 / 72.0); }
    int get_default_font_size() const override { return font_px; }
    const char* get_default_font_name() const override { return force_serif ? "serif" : "sans-serif"; }
    void draw_list_marker(litehtml::uint_ptr, const litehtml::list_marker& m) override {
        int r = std::max(2, std::min(m.pos.width, m.pos.height) / 2);
        int cx = m.pos.x + m.pos.width / 2, cy = m.pos.y + m.pos.height / 2;
        switch (m.marker_type) {
            case litehtml::list_style_type_circle: fill_circle(cx, cy, r, col(m.color), true); break;
            case litehtml::list_style_type_disc: fill_circle(cx, cy, r, col(m.color)); break;
            case litehtml::list_style_type_square: fill_rect({cx - r, cy - r, 2 * r, 2 * r}, col(m.color)); break;
            default: break;
        }
    }
    void load_image(const char* src, const char* baseurl, bool) override {
        if (!src || !*src) return;
        ensure_image(key_for(src, baseurl));
    }
    void get_image_size(const char* src, const char* baseurl, litehtml::size& sz) override {
        auto im = find_image(key_for(src, baseurl));
        if (im) { sz.width = (int)lround(im->ow * scale); sz.height = (int)lround(im->oh * scale); } else { sz.width = 0; sz.height = 0; }
    }
    void draw_background(litehtml::uint_ptr, const vector<litehtml::background_paint>& bgs) override {
        for (int i = (int)bgs.size() - 1; i >= 0; i--) {
            const auto& bg = bgs[i];
            if (g_collect && !bg.image.empty() && bg.clip_box.height > 0) g_items.push_back({bg.clip_box.y, bg.clip_box.y + bg.clip_box.height});
            Rect box = isect({bg.clip_box.x, bg.clip_box.y, bg.clip_box.width, bg.clip_box.height}, FB.clip);
            if (box.w <= 0 || box.h <= 0) continue;
            if (i == (int)bgs.size() - 1 && bg.color.alpha > 0) fill_rect(box, col(bg.color), bg.color.alpha);
            if (bg.image.empty()) continue;
            auto im = find_image(key_for(bg.image.c_str(), bg.baseurl.c_str()));
            if (!im || bg.image_size.width <= 0 || bg.image_size.height <= 0) continue;
            int tw = bg.image_size.width, th = bg.image_size.height;
            bool rx = bg.repeat == litehtml::background_repeat_repeat || bg.repeat == litehtml::background_repeat_repeat_x;
            bool ry = bg.repeat == litehtml::background_repeat_repeat || bg.repeat == litehtml::background_repeat_repeat_y;
            vector<int> sxs(box.w, -1);
            for (int x = 0; x < box.w; x++) {
                int dx = box.x + x - bg.position_x;
                if (rx) dx = ((dx % tw) + tw) % tw;
                if (dx < 0 || dx >= tw) continue;
                sxs[x] = (int)((int64_t)dx * im->w / tw);
            }
            for (int y = 0; y < box.h; y++) {
                int dy = box.y + y - bg.position_y;
                if (ry) dy = ((dy % th) + th) % th;
                if (dy < 0 || dy >= th) continue;
                int sy = (int)((int64_t)dy * im->h / th);
                const uint32_t* srow = &im->px[(size_t)sy * im->w];
                uint32_t* drow = &FB.px[(size_t)(box.y + y) * FB.w + box.x];
                for (int x = 0; x < box.w; x++) {
                    if (sxs[x] < 0) continue;
                    uint32_t s = srow[sxs[x]];
                    blendpx(drow[x], (s >> 16) & 255, (s >> 8) & 255, s & 255, s >> 24);
                }
            }
        }
    }
    void draw_borders(litehtml::uint_ptr, const litehtml::borders& b, const litehtml::position& p, bool) override {
        auto side = [&](const litehtml::border& s, Rect r) {
            if (s.width > 0 && s.style != litehtml::border_style_none && s.style != litehtml::border_style_hidden)
                fill_rect(r, col(s.color), s.color.alpha);
        };
        side(b.left, {p.x, p.y, b.left.width, p.height});
        side(b.right, {p.x + p.width - b.right.width, p.y, b.right.width, p.height});
        side(b.top, {p.x, p.y, p.width, b.top.width});
        side(b.bottom, {p.x, p.y + p.height - b.bottom.width, p.width, b.bottom.width});
    }
    void set_caption(const char* c) override { load_title = c ? c : ""; }
    void set_base_url(const char* u) override { if (u && *u) load_base = resolve_url(load_base, u); }
    void link(const std::shared_ptr<litehtml::document>&, const litehtml::element::ptr&) override {}
    void on_anchor_click(const char*, const litehtml::element::ptr&) override {}
    void set_cursor(const char*) override {}
    void transform_text(litehtml::string& t, litehtml::text_transform tt) override {
        if (tt == litehtml::text_transform_uppercase) for (auto& c : t) c = (char)toupper((unsigned char)c);
        else if (tt == litehtml::text_transform_lowercase) for (auto& c : t) c = (char)tolower((unsigned char)c);
        else if (tt == litehtml::text_transform_capitalize) { bool st = true; for (auto& c : t) { if (st) c = (char)toupper((unsigned char)c); st = (c == ' '); } }
    }
    // Fetch (or take from the cache) one stylesheet. Counts against the per-page style budget only when it hits the network.
    bool load_css(const string& full, string& text) {
        {
            std::lock_guard<std::mutex> lk(img_mx);
            auto it = css_cache.find(full);
            if (it != css_cache.end()) { text = it->second; return true; }
        }
        if (!tl_worker || g_in_probe) return false;
        guard_check();
        if (css_files >= CSS_MAX_FILES || job_css_bytes >= CSS_MAX_BYTES) { css_skipped++; css_done++; progress_update(); return false; }   // style budget used up
        string data;
        bool ok = http_get(full, data, nullptr, nullptr, 1024u << 10, 10, job_gen);
        css_done++; progress_update();
        if (!ok) return false;
        if (g_set.safe_layout) data = defang_layout(data);
        css_files++; job_css_bytes += data.size();
        {
            std::lock_guard<std::mutex> lk(img_mx);
            if (css_bytes > (8u << 20)) { css_cache.clear(); css_bytes = 0; }
            css_cache[full] = data; css_bytes += data.size();
        }
        text = data;
        return true;
    }
    void import_css(litehtml::string& text, const litehtml::string& url, litehtml::string& baseurl) override {
        if (!css_enabled) return;
        string full = resolve_url(baseurl.empty() ? base_for_thread() : baseurl, url);
        string data;
        if (load_css(full, data)) { text = data; baseurl = full; }
    }
    void lock_all() { img_mx.lock(); }      // taken around fork() so the child never inherits a lock held by another thread
    void unlock_all() { img_mx.unlock(); }
    void set_clip(const litehtml::position& p, const litehtml::border_radiuses&) override {
        clips.push_back(FB.clip);
        FB.clip = isect(FB.clip, {p.x, p.y, p.width, p.height});
    }
    void del_clip() override { if (!clips.empty()) { FB.clip = clips.back(); clips.pop_back(); } }
    void get_client_rect(litehtml::position& c) const override { c = litehtml::position(0, 0, pw, ph); }
    litehtml::element::ptr create_element(const char* tag, const litehtml::string_map&, const std::shared_ptr<litehtml::document>& d) override {
        if (tag && !strcmp(tag, "a")) return std::make_shared<LinkEl>(d);
        if (tag && !strcmp(tag, "input")) return std::make_shared<InputEl>(d);
        if (tag && !strcmp(tag, "textarea")) return std::make_shared<TextareaEl>(d);
        return nullptr;
    }
    void get_media_features(litehtml::media_features& m) const override {
        m.type = litehtml::media_type_screen; m.width = pw; m.height = ph; m.device_width = pw; m.device_height = ph;
        m.color = 8; m.monochrome = 0; m.color_index = 256; m.resolution = 96;
    }
    void get_language(litehtml::string& l, litehtml::string& c) const override { l = "en"; c = "en-US"; }

private:
    std::mutex img_mx;
    std::unordered_map<string, std::shared_ptr<Img>> images;
    std::unordered_map<string, string> css_cache;
    size_t img_bytes = 0, css_bytes = 0;
};
static Container g_cont;

// settings are saved next to the app (settings.txt) so zoom and data-saving choices survive restarts
static void load_settings() {
    FILE* f = fopen((g_dir + "/settings.txt").c_str(), "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        string k = line; while (!k.empty() && (k.back() == '\n' || k.back() == '\r')) k.pop_back();
        size_t eq = k.find('='); if (eq == string::npos) continue;
        string key = k.substr(0, eq), v = k.substr(eq + 1);
        if (key == "images") g_set.images = v != "0";
        else if (key == "css") g_set.css = v != "0";
        else if (key == "cookies") g_set.cookies = v != "0";
        else if (key == "orient") g_set.book_cw = v == "cw";
        else if (key == "maxkb") g_set.maxkb = std::max(100, atoi(v.c_str()));
        else if (key == "zoom") g_set.zoom = std::max(50, std::min(300, atoi(v.c_str())));
        else if (key == "safe") g_set.safe_layout = v != "0";
        else if (key == "probe") g_set.probe = v != "0";
        else if (key == "timeout") g_set.timeout_s = std::max(5, std::min(600, atoi(v.c_str())));
        else if (key == "js") g_set.js = v != "0";
        else if (key == "lbg") { uint32_t c; if (parse_color(v, c)) g_set.light_bg = c; }
        else if (key == "lfg") { uint32_t c; if (parse_color(v, c)) g_set.light_fg = c; }
    }
    fclose(f);
}
static void save_settings() {
    FILE* f = fopen((g_dir + "/settings.txt").c_str(), "w");
    if (!f) return;
    fprintf(f, "lbg=%06x\nlfg=%06x\n", (unsigned)(g_set.light_bg & 0xffffffu), (unsigned)(g_set.light_fg & 0xffffffu));
    fprintf(f, "images=%d\ncss=%d\ncookies=%d\norient=%s\nmaxkb=%d\nzoom=%d\nsafe=%d\nprobe=%d\ntimeout=%d\n", g_set.images, g_set.css, g_set.cookies, g_set.book_cw ? "cw" : "ccw", g_set.maxkb, g_set.zoom, g_set.safe_layout, g_set.probe, g_set.timeout_s);
    fprintf(f, "js=%d\n", g_set.js);
    fclose(f);
}
static void apply_settings() {
    g_cont.images_enabled = g_set.images;
    g_cont.css_enabled = g_set.css;
    g_cookies_on = g_set.cookies;
}

// ----------------------------------------------------------------------------------------------
// page loading worker
// ----------------------------------------------------------------------------------------------
struct Link { Rect r; string href; int field = -1; int js = -1; };
struct Field {
    string name, type, value, placeholder;
    int form = -1; bool checked = false, text = false, submit = false;
    bool area = false, select = false, toggle = false, file = false, button = false; // 56
    vector<std::pair<string, string>> opts;   // select: (value, label)
    int sel = 0;
    string filepath;                          // file input: chosen file
};
struct FormInfo { string action, method, enctype; };
struct Post { string body, ct; };
struct Job { int gen = 0; string url; Post post; bool reuse = false, book = false; string html, final_url; double scale = 1.25; int pw = 1024, ph = 768; string title_override; };
struct JsPage;
struct Result {
    int gen = 0; bool ready = false, reuse = false;
    litehtml::document::ptr doc;
    string html, final_url, title, base, info;
    vector<Link> links;
    vector<Field> fields; vector<FormInfo> forms;
    int width = 0, height = 0;
    int js_scripts = 0, js_errors = 0; string js_log, js_nav;
    JsPage* js_page = nullptr;
    vector<std::pair<int, Rect>> js_rects;
};
static std::mutex g_jobmx;
static std::condition_variable g_jobcv;
static Job g_job; static bool g_has_job = false, g_quit = false;
static Result g_res;

static string html_escape(const string& s) {
    string o;
    for (char c : s) { if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '&') o += "&amp;"; else o += c; }
    return o;
}
static string latin1_to_utf8(const string& s) {
    string o;
    for (unsigned char c : s) { if (c < 0x80) o += (char)c; else { o += (char)(0xC0 | (c >> 6)); o += (char)(0x80 | (c & 0x3F)); } }
    return o;
}
static string lower(string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }
static string bookmarks_path() { return g_dir + "/bookmarks.txt"; }
struct Bookmark { string url, title; };
static void save_bookmarks(const vector<Bookmark>& v);
static vector<Bookmark> load_bookmarks() {
    vector<Bookmark> v;
    FILE* f = fopen(bookmarks_path().c_str(), "r");
    if (!f) {   // first run: default bookmarks, removable like any other bookmark. add more with a , and then the same {"url", "Name"} structure
        v = {{"https://en.wikipedia.org/", "Wikipedia"}};
        save_bookmarks(v);
        return v;
    }
    char line[4096];
    while (fgets(line, sizeof line, f)) {
        string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        size_t t = s.find('\t');
        if (s.empty()) continue;
        v.push_back(t == string::npos ? Bookmark{s, s} : Bookmark{s.substr(0, t), s.substr(t + 1)});
    }
    fclose(f);
    return v;
}
static void save_bookmarks(const vector<Bookmark>& v) {
    FILE* f = fopen(bookmarks_path().c_str(), "w");
    if (!f) return;
    for (auto& b : v) fprintf(f, "%s\t%s\n", b.url.c_str(), b.title.c_str());
    fclose(f);
}
static string page_wrap(const string& body) {
    string bg = g_set.css ? "#ffffff" : hex_color(g_set.light_bg), fg = g_set.css ? "#222222" : hex_color(g_set.light_fg);
    return "<html><head><title>Lite Browser</title></head><body style=\"background:" + bg + ";color:" + fg + ";font-family:sans-serif;margin:18px\">" + body + "</body></html>";
}
static string fmt_bytes(long long b) {
    if (b < 1024) return std::to_string(b) + " B";
    if (b < 10 * 1024 * 1024) return std::to_string(b / 1024) + " KB";
    return std::to_string(b / (1024 * 1024)) + " MB";
}
static string urlencode(const string& s);
struct HistLog { string url, title; };
static vector<HistLog> g_histlog;
static bool g_histlog_loaded = false;
static string history_path() { return g_dir + "/history.txt"; }
static void load_history_log() {
    if (g_histlog_loaded) return; g_histlog_loaded = true;
    FILE* f = fopen(history_path().c_str(), "r"); if (!f) return;
    char line[4096];
    while (fgets(line, sizeof line, f)) {
        string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        if (s.empty()) continue;
        size_t t = s.find('\t');
        g_histlog.push_back(t == string::npos ? HistLog{s, s} : HistLog{s.substr(0, t), s.substr(t + 1)});
    }
    fclose(f);
}
static void save_history_log() {
    FILE* f = fopen(history_path().c_str(), "w"); if (!f) return;
    for (auto& e : g_histlog) fprintf(f, "%s\t%s\n", e.url.c_str(), e.title.c_str());
    fclose(f);
}
static void record_history(const string& url, const string& title) {
    if (url.empty() || url.rfind("about:", 0) == 0) return;
    load_history_log();
    string t = title.empty() ? url : title;
    for (auto& c : t) if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    for (size_t i = 0; i < g_histlog.size(); i++) if (g_histlog[i].url == url) { g_histlog.erase(g_histlog.begin() + (long)i); break; }
    g_histlog.push_back({url, t});
    while (g_histlog.size() > 500) g_histlog.erase(g_histlog.begin());
    save_history_log();
}
static string history_html() {
    load_history_log();
    string h = "<h1>History</h1><p><a href=\"about:history-clear\">Clear history</a> &nbsp; <a href=\"about:home\">Home</a></p>";
    if (g_histlog.empty()) h += "<p>No pages visited yet.</p>";
    for (int i = (int)g_histlog.size() - 1; i >= 0; i--) {
        auto& e = g_histlog[(size_t)i];
        h += "<p><a href=\"" + html_escape(e.url) + "\">" + html_escape(e.title) + "</a><br><small>" + html_escape(e.url) + "</small> &nbsp; <a href=\"about:history-remove?u=" + urlencode(e.url) + "\">remove</a></p>";
    }
    return page_wrap(h);
}
static string downloads_html() {
    ensure_downloads_dir(); string dir = downloads_dir();
    string h = "<h1>Downloads</h1><p>Saved in <b>" + html_escape(dir) + "</b> (BR_DOWNLOAD_DIR overrides). Tap a file link, or press Download on a page.</p>";
    if (g_dl_active.load()) h += "<p><b>Downloading...</b></p>";
    string m = download_message(); if (!m.empty()) h += "<p>" + html_escape(m) + "</p>";
    bool any = false;
    if (DIR* d = opendir(dir.c_str())) {
        vector<string> names;
        while (struct dirent* e = readdir(d)) { string n = e->d_name; if (!n.empty() && n[0] != '.' && !(n.size() > 5 && n.compare(n.size() - 5, 5, ".part") == 0)) names.push_back(n); }
        closedir(d); std::sort(names.begin(), names.end());
        for (auto& n : names) { struct stat st; string full = dir + "/" + n; if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) { any = true; h += "<p><b>" + html_escape(n) + "</b> &nbsp; " + fmt_bytes((long long)st.st_size) + "</p>"; } }
    }
    if (!any) h += "<p>No downloaded files yet.</p>";
    h += "<p style=\"margin-top:28px\"><a href=\"about:history\">History</a> &nbsp; <a href=\"about:home\">Home</a></p>";
    return page_wrap(h);
}
static string home_html() {
    string h = "<h1>Lite Browser</h1><p>Type a web address or search on the bottom screen, then tap <b>Go</b>.</p><h3>Bookmarks</h3>";
    auto bm = load_bookmarks();
    if (bm.empty()) h += "<p>None. Press <b>Mark</b> on a page to add it.</p>";
    for (auto& b : bm)
        h += "<p><a href=\"" + html_escape(b.url) + "\">" + html_escape(b.title.empty() ? b.url : b.title) + "</a> &nbsp; "
             "<a href=\"about:remove?u=" + urlencode(b.url) + "\" style=\"color:#999;font-size:smaller\">remove</a></p>";
    h += "<p style=\"margin-top:28px\"><a href=\"about:history\">History</a> &nbsp;&nbsp; <a href=\"about:downloads\">Downloads</a> &nbsp;&nbsp; <a href=\"about:help\">Help</a></p>";
    return page_wrap(h);
}
static string help_html() {
    return page_wrap("<h1>Help</h1><h3>Screens</h3><p><b>Swap</b> puts the page on the touchscreen (drag to scroll, tap links; text boxes bring up a keyboard). "
        "<b>Wide</b> spreads the page over both screens. <b>Book</b> turns the device on its side and lays the text out as two pages: drag up/down to scroll, swipe sideways (or L/R) to turn the page, and <b>Swap</b> (or Select+B) exchanges the two pages so you can tap links on either. "
        "<b>Keys</b> goes back to the address bar and keyboard. Select+X cycles the screens.</p>"
        "<h3>Pad</h3><p>D-pad up/down or left stick: scroll. D-pad left/right: select the previous/next link or form control, <b>A</b> activates it. Book mode: D-Pad up/down turn page."
        "<b>B</b>: back, <b>X</b>: forward, <b>Y</b>: reload, <b>L/R</b>: page up/down (turn the page in book mode), <b>Start</b>: home. "
        "<b>Select</b>+L/R: zoom, Select+Y: light mode on/off, Select+Start: quit.</p>"
        "<h3>Zoom</h3><p>Use <b>Zoom-</b> and <b>Zoom+</b>, Select+L/R, or pinch on the touchscreen.</p>"
        "<p>JavaScript is off by default and experimental: scripts run on load and on tap/click, and timers keep running. Type <b>view-source:</b> before an address to see what a site sent.</p>"
        "<p><a href=\"about:home\">Back to the home page</a></p>");
}
static string g_js_log_all;
static string jslog_html() {
    string h = "<h1>JavaScript log</h1><p><a href=\"about:settings\">Settings</a> &nbsp; <a href=\"about:home\">Home</a></p>";
    h += "<p><small>Errors and console output from page scripts, newest at the bottom. Not saved across restarts.</small></p>";
    h += "<pre>" + html_escape(g_js_log_all.empty() ? string("(no JS activity logged yet)") : g_js_log_all) + "</pre>";
    return page_wrap(h);
}
static string settings_html() {
    auto onoff = [](bool v, const char* key) {
        return string("<b>") + (v ? "ON" : "OFF") + "</b> &nbsp; <a href=\"about:set?" + key + "=" + (v ? "0" : "1") + "\">turn " + (v ? "off" : "on") + "</a>";
    };
    string h = "<h1>Settings</h1><h3>Load less data</h3>";
    h += "<p>Images: " + onoff(g_set.images, "images") + "</p>";
    h += "<p>Page styles (stylesheets): " + onoff(g_set.css, "css") + "</p>";
    h += "<p>Page size limit: <b>" + (g_set.maxkb >= 1024 ? std::to_string(g_set.maxkb / 1024) + " MB" : std::to_string(g_set.maxkb) + " KB") + "</b> &nbsp; "
         "<a href=\"about:set?maxkb=300\">300 KB</a> &nbsp; <a href=\"about:set?maxkb=1024\">1 MB</a> &nbsp; <a href=\"about:set?maxkb=8192\">8 MB</a> &nbsp; <a href=\"about:set?maxkb=16384\">16 MB</a></p>";
    h += "<p><a href=\"about:set?light=1\">Light mode</a> (images and styles off, 300 KB limit) &nbsp;&nbsp; <a href=\"about:set?light=0\">Normal mode</a></p>";
    h += "<p>Light-mode colors (used when page styles are off): text <b>" + hex_color(g_set.light_fg) + "</b>, background <b>" + hex_color(g_set.light_bg) + "</b><br>" +
         "<a href=\"about:set?theme=paper\">Paper</a> &nbsp; <a href=\"about:set?theme=sepia\">Sepia</a> &nbsp; <a href=\"about:set?theme=dark\">Dark</a> &nbsp; " +
         "<a href=\"about:set?theme=contrast\">High contrast</a> &nbsp; <a href=\"about:set?swapcol=1\">Swap text/background</a><br>" +
         "<small>Custom: type about:set?fg=112233&amp;bg=ffdddd in the address bar, then Go.</small></p>";
    h += "<p>Give up on a page after: <b>" + std::to_string(g_set.timeout_s) + " s</b> &nbsp; <a href=\"about:set?timeout=30\">30 s</a> &nbsp; <a href=\"about:set?timeout=60\">60 s</a> &nbsp; <a href=\"about:set?timeout=120\">2 min</a></p>";
    h += "<p>Simplify page layout (flex and grid become plain blocks): " + onoff(g_set.safe_layout, "safe") + " <br><small>Keeps big sites from freezing the browser. Turn it off only to experiment.</small></p>";
    h += "<p>Test big pages first (stops a page that would freeze or run out of memory): " + onoff(g_set.probe, "probe") + "</p>";
    h += "<p>JavaScript (experimental; scripts run on load and on tap/click, and may change the page): " + onoff(g_set.js, "js") + "</p>";
    h += "<p><a href=\"about:jslog\">JavaScript log</a> (errors from the last pages visited)</p>";
    h += "<p>Downloaded this session: <b>" + fmt_bytes(g_bytes_total.load()) + "</b></p>";
    h += "<h3>Reading</h3><p>Zoom: <b>" + std::to_string(g_set.zoom) + "%</b> &nbsp; <a href=\"about:set?zoom=100\">reset to 100%</a> (change it with Zoom- / Zoom+)</p>";
    h += string("<p>Book mode: device turned <b>") + (g_set.book_cw ? "clockwise" : "counter-clockwise") + "</b> &nbsp; "
         "<a href=\"about:set?orient=" + (g_set.book_cw ? "ccw" : "cw") + "\">switch to " + (g_set.book_cw ? "counter-clockwise" : "clockwise") + "</a></p>";
    h += "<h3>Privacy</h3><p>Cookies and logins: " + onoff(g_set.cookies, "cookies") + "</p>";
    h += "<p style=\"margin-top:28px\"><a href=\"about:home\">Home</a> &nbsp;&nbsp; <a href=\"about:help\">Help</a> &nbsp;&nbsp; <a href=\"about:quit\">Quit the browser</a></p>";
    return page_wrap(h);
}
static string error_page(const string& url, const string& msg) {
    return page_wrap("<h2>Can't open this page</h2><p>" + html_escape(url) + "</p><p><b>" + html_escape(msg) + "</b></p>");
}

static string attr_value(const string& tag, const char* name) {   // href="..." out of a "<link ...>" tag text
    string lt = lower(tag), key = string(name);
    size_t p = 0;
    while ((p = lt.find(key, p)) != string::npos) {
        bool boundary = p > 0 && isspace((unsigned char)lt[p - 1]);
        size_t k = p + key.size();
        while (k < lt.size() && isspace((unsigned char)lt[k])) k++;
        if (boundary && k < lt.size() && lt[k] == '=') {
            k++;
            while (k < tag.size() && isspace((unsigned char)tag[k])) k++;
            if (k >= tag.size()) return "";
            char q = tag[k];
            size_t e;
            if (q == '"' || q == '\'') { k++; e = tag.find(q, k); } else { e = k; while (e < tag.size() && !isspace((unsigned char)tag[e])) e++; }
            string v = tag.substr(k, e == string::npos ? string::npos : e - k), out; size_t i = 0;
            while (i < v.size()) { if (v.compare(i, 5, "&amp;") == 0) { out += '&'; i += 5; } else out += v[i++]; }
            return out;
        }
        p = k;
    }
    return "";
}
static void prefetch_css(const string& html, const string& base) {   // get the page's stylesheets into the cache before layout, so layout itself does no network
    if (!g_set.css) return;
    size_t p = 0;
    while ((p = html.find('<', p)) != string::npos) {
        if (tag_at(html, p, "link")) {
            size_t e = html.find('>', p);
            if (e == string::npos) break;
            string tag = html.substr(p, e - p), lt = lower(tag);
            if (lt.find("stylesheet") != string::npos && lt.find("media=\"print\"") == string::npos) {
                string href = attr_value(tag, "href");
                string text;
                if (!href.empty()) g_cont.load_css(resolve_url(base, href), text);
            }
            p = e;
        }
        p++;
    }
}
// Lay the page out in a throwaway child process first. If that hangs or eats memory, kill it and report an error instead of freezing the device.
// returns 0 ok, 1 too slow, 2 too much memory, 3 failed, -1 superseded
static int probe_layout(const string& html, const string& master, int pw, double cpu_s) {
    std::mutex& gc = GCmx;
    g_cont.lock_all(); gc.lock(); g_status_mx.lock();
    pid_t pid = fork();
    if (pid == 0) {   // child
        g_status_mx.unlock(); gc.unlock(); g_cont.unlock_all();
        g_in_probe = true;
        struct rlimit rl; rl.rlim_cur = (rlim_t)std::max(5.0, cpu_s) + 1; rl.rlim_max = rl.rlim_cur + 2; setrlimit(RLIMIT_CPU, &rl);
        try {
            auto d = litehtml::document::createFromString(html.c_str(), &g_cont, master.c_str());
            if (d) d->render(pw);
        } catch (JobAbort& a) { _exit(a.kind == "memory" ? 2 : 1); }
        catch (std::bad_alloc&) { _exit(2); }
        catch (...) { _exit(3); }
        _exit(0);
    }
    g_status_mx.unlock(); gc.unlock(); g_cont.unlock_all();
    if (pid < 0) return 0;   // cannot fork here: skip the check rather than refuse the page
    for (;;) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            if (WIFEXITED(st)) { int c = WEXITSTATUS(st); return c == 0 ? 0 : (c == 1 ? 1 : (c == 2 ? 2 : 3)); }
            if (WIFSIGNALED(st)) return (WTERMSIG(st) == SIGXCPU || WTERMSIG(st) == SIGKILL) ? 1 : 3;
            return 3;
        }
        int bad = 0;
        if (g_job_gen.load() != g_gen.load()) bad = -1;
        else { long long d = g_deadline_ms.load(); if (d && now_ms() > d) bad = 1; }
        if (!bad) {
            char path[64]; snprintf(path, sizeof path, "/proc/%d/statm", (int)pid);
            if (FILE* f = fopen(path, "r")) { long a = 0, b = 0; if (fscanf(f, "%ld %ld", &a, &b) == 2 && (size_t)b * (size_t)(sysconf(_SC_PAGESIZE) / 1024) > g_mem_soft_kb) bad = 2; fclose(f); }
        }
        if (bad) { kill(pid, SIGKILL); waitpid(pid, &st, 0); return bad; }
        usleep(20000);
    }
}

// Form controls are sized in px from the current zoom (1em = 16 css px * zoom scale), so they grow with the text.
static string master_css_for(double S) {
    double E = 16 * S;
    auto px = [&](double em) { return std::to_string((int)lround(em * E)) + "px"; };
    string c = litehtml::master_css;
    if (!g_set.css) {   // Light mode: our colors replace litehtml's default page colors
        string bg = hex_color(g_set.light_bg), fg = hex_color(g_set.light_fg);
        c += "html, body { background-color: " + bg + "; color: " + fg + "; }\n";
        c += "a { color: " + hex_color(light_link_color()) + "; }\n";
    }
    c += "\ninput { display: inline-block; width: " + px(13) + "; height: " + px(1.45) + "; padding: " + px(0.2) + " " + px(0.45) + "; border: 1px solid #767676; background-color: #ffffff; color: #000000; }\n";
    c += "input[type=\"submit\"], input[type=\"button\"], input[type=\"reset\"] { width: auto; height: auto; padding: " + px(0.25) + " " + px(0.9) + "; background-color: #e4e4e4; border: 1px solid #6b6b6b; }\n";
    c += "input[type=\"image\"] { width: auto; height: auto; border: 0; background-color: transparent; padding: 0; }\n";
    c += "input[type=\"hidden\"] { display: none; }\n";
    c += "input[type=\"checkbox\"] { width: " + px(1.05) + "; height: " + px(1.05) + "; padding: 0; margin: 0 " + px(0.35) + "; border: 1px solid #767676; background-color: #ffffff; }\n";
    c += "input[type=\"radio\"] { width: " + px(1.05) + "; height: " + px(1.05) + "; padding: 0; margin: 0 " + px(0.35) + "; border: 0; background-color: transparent; }\n";
    c += "input[type=\"file\"] { width: " + px(15) + "; }\n";
    c += "textarea { display: inline-block; width: " + px(20) + "; height: " + px(5.5) + "; padding: " + px(0.2) + " " + px(0.45) + "; border: 1px solid #767676; background-color: #ffffff; color: #000000; }\n";
    c += "select { display: inline-block; width: " + px(12) + "; height: " + px(1.45) + "; padding: " + px(0.2) + " " + px(0.45) + "; border: 1px solid #767676; background-color: #ffffff; color: #000000; }\n";
    c += "button { padding: " + px(0.25) + " " + px(0.9) + "; border: 1px solid #6b6b6b; background-color: #e4e4e4; color: #000000; }\n";
    return c;
}
// GitHub loads release assets through <include-fragment src=".../expanded_assets/<tag>">,
// which only JavaScript fetches: a no-JS browser gets "Assets N / Loading" and no links.
// Fetch those fragments here and splice them in (strip_bloat() runs afterwards and cleans them).
static string expand_include_fragments(const string& html_in, const string& base_url, int gen) {
    string html = html_in, low = lower(html_in);
    struct Span { size_t b, e; string src, frag; };
    vector<Span> spans;
    for (size_t p = 0; (p = low.find("<include-fragment", p)) != string::npos;) {
        size_t gt = html_in.find('>', p);
        if (gt == string::npos) break;
        size_t e = gt + 1;
        if (html_in[gt - 1] != '/') { size_t close = low.find("</include-fragment", gt); if (close != string::npos) { size_t cg = html_in.find('>', close); if (cg != string::npos) e = cg + 1; } }
        string src = attr_value(html_in.substr(p, gt - p), "src");
        if (!src.empty()) {
            string url = resolve_url(base_url, src);
            bool dup = false; for (auto& s : spans) if (s.src == url) dup = true;
            if (!dup && spans.size() < 10 && lower(url).find("/expanded_assets/") != string::npos) spans.push_back({p, e, url, ""});
        }
        p = e;
    }
    for (auto& s : spans) {
        string frag;
        if (http_get(s.src, frag, nullptr, nullptr, 512u * 1024, 10, gen) && lower(frag).find("href") != string::npos) s.frag = frag;
    }
    for (int i = (int)spans.size() - 1; i >= 0; i--) { const Span& s = spans[(size_t)i]; if (!s.frag.empty()) html.replace(s.b, s.e - s.b, s.frag); }
    return html;
}
static string github_repo_banner(const string& html_in, const string& base_url) {
    string lb = lower(base_url);
    size_t scheme = lb.find("://");
    if (scheme == string::npos) return html_in;
    size_t slash = lb.find('/', scheme + 3);
    if (slash == string::npos) return html_in;
    string host = lb.substr(scheme + 3, slash - scheme - 3);
    if (host != "github.com" && host != "www.github.com") return html_in;
    string path = base_url.substr(slash);
    vector<string> seg;
    for (size_t i = 0; i < path.size();) { size_t j = path.find_first_of("/?#", i); if (j == string::npos) j = path.size(); if (j > i) seg.push_back(path.substr(i, j - i)); if (j >= path.size() || path[j] == '?' || path[j] == '#') break; i = j + 1; }
    if (seg.size() < 2) return html_in;
    for (auto& s : seg) for (char c : s) if (!(isalnum((unsigned char)c) || c == '.' || c == '-' || c == '_')) return html_in;
    if (!(seg.size() == 2 || (seg.size() == 3 && seg[2] == "releases"))) return html_in;
    string repo = "https://github.com/" + seg[0] + "/" + seg[1];
    string banner = "<div style=\"background:#ddf4ff;color:#0969da;padding:8px;margin:6px;font-family:sans-serif\"><b>Downloads:</b> <a href=\"" + repo + "/releases/latest\">Latest release</a> &nbsp; <a href=\"" + repo + "/releases\">All releases</a></div>\n";
    string low = lower(html_in);
    size_t body = low.find("<body");
    if (body != string::npos) { size_t gt = html_in.find('>', body); if (gt != string::npos) return html_in.substr(0, gt + 1) + banner + html_in.substr(gt + 1); }
    return banner + html_in;
}
// ----------------------------------------------------------------------------------------------
// JavaScript Phase 1/2 (experimental, default off): QuickJS-NG runs page scripts on the worker
// thread against a read-only snapshot of the litehtml tree. No DOM mutation, no fetch/XHR yet:
// location.assign() and location.href= are recorded in js_nav instead of navigating. Scripts are
// fetched/collected before strip_bloat() removes them, then run after litehtml has rendered.
// ----------------------------------------------------------------------------------------------
struct JsScript { string code, name; int kind = 0; };   // kind: 0 classic, 1 module (deferred), 2 import map
struct JsTimer { JSValue cb; long long due = 0; int every = 0, id = 0; };
struct JsPage {
    JSRuntime* rt = nullptr; JSContext* ctx = nullptr;
    vector<JsTimer> timers; int next_id = 1;
    string log; int errors = 0; long long deadline = 0; int gen = 0;
    std::vector<std::pair<void*, string>> rejected;   // promises rejected and not (yet) handled
    string url; int mod_count = 0; size_t mod_bytes = 0;   // ES modules: page address (base for bare/inline), loader budget
};
static bool js_deadline_hit(JsPage* p) {
    if (!p) return true;
    if (p->deadline && now_ms() > p->deadline) return true;
    return p->gen && g_gen.load() != p->gen;
}
static int js_interrupt(JSContext*, void* opaque) { return js_deadline_hit((JsPage*)opaque) ? 1 : 0; }
static string js_str(JSContext* ctx, JSValueConst v) {
    if (!ctx) return "";
    const char* s = JS_ToCString(ctx, v);
    if (!s) return "";
    string o = s; JS_FreeCString(ctx, s); return o;
}
static void js_append_log(JsPage* p, const string& line) {
    LOG("[js] %s", line.c_str());
    if (p && p->log.size() < 8000) { if (!p->log.empty()) p->log += "\n"; p->log += line; }
}
static void js_report(JsPage* p, const string& where) {
    if (!p || !p->ctx) return;
    JSValue e = JS_GetException(p->ctx);
    string line = "error: " + where + ": " + js_str(p->ctx, e);
    if (JS_IsObject(e)) {   // add the first stack frames so a device log says *where* it failed
        JSValue st = JS_GetPropertyStr(p->ctx, e, "stack");
        if (JS_IsString(st)) {
            string t = js_str(p->ctx, st); size_t pos = 0; int n = 0; string out;
            while (pos < t.size() && n < 4) { size_t nl = t.find('\n', pos); string ln = t.substr(pos, nl == string::npos ? string::npos : nl - pos); if (!ln.empty()) { out += " | " + ln; n++; } if (nl == string::npos) break; pos = nl + 1; }
            line += out;
        }
        JS_FreeValue(p->ctx, st);
    }
    JS_FreeValue(p->ctx, e);
    js_append_log(p, line);
    p->errors++;
}
static void js_log_line(JsPage* p, const char* kind, JSContext* ctx, int argc, JSValueConst* argv) {
    string line = kind; line += ":";
    for (int i = 0; i < argc; i++) { line += (i ? " " : " "); line += js_str(ctx, argv[i]); }
    js_append_log(p, line);
}
static JSValue js_console_log(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) { js_log_line((JsPage*)JS_GetContextOpaque(ctx), "log", ctx, argc, argv); return JS_UNDEFINED; }
static JSValue js_console_info(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) { js_log_line((JsPage*)JS_GetContextOpaque(ctx), "info", ctx, argc, argv); return JS_UNDEFINED; }
static JSValue js_console_warn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) { js_log_line((JsPage*)JS_GetContextOpaque(ctx), "warn", ctx, argc, argv); return JS_UNDEFINED; }
static JSValue js_console_error(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) { js_log_line((JsPage*)JS_GetContextOpaque(ctx), "error", ctx, argc, argv); return JS_UNDEFINED; }
static JSValue js_add_timer(JsPage* p, JSContext* ctx, JSValueConst cb, int delay, int every) {
    if (!p || !JS_IsFunction(ctx, cb)) return JS_NewInt32(ctx, -1);
    JsTimer t; t.cb = JS_DupValue(ctx, cb); t.every = every; t.id = p->next_id++;
    t.due = now_ms() + std::max(0, std::min(delay, 60000));
    p->timers.push_back(t);
    return JS_NewInt32(ctx, t.id);
}
static JSValue js_set_timeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    JsPage* p = (JsPage*)JS_GetContextOpaque(ctx);
    int delay = argc > 1 ? atoi(js_str(ctx, argv[1]).c_str()) : 0;
    return js_add_timer(p, ctx, argc ? argv[0] : JS_UNDEFINED, delay, 0);
}
static JSValue js_set_interval(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    JsPage* p = (JsPage*)JS_GetContextOpaque(ctx);
    int delay = argc > 1 ? atoi(js_str(ctx, argv[1]).c_str()) : 0;
    int every = std::max(25, delay);
    return js_add_timer(p, ctx, argc ? argv[0] : JS_UNDEFINED, every, every);
}
static JSValue js_clear_timer(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    JsPage* p = (JsPage*)JS_GetContextOpaque(ctx);
    int id = argc ? atoi(js_str(ctx, argv[0]).c_str()) : -1;
    if (p) for (size_t i = 0; i < p->timers.size(); i++) if (p->timers[i].id == id) {
        JS_FreeValue(ctx, p->timers[i].cb);
        p->timers.erase(p->timers.begin() + (long)i);
        break;
    }
    return JS_UNDEFINED;
}
static string js_quote(const string& s) {
    string o = "\""; char b[8];
    for (unsigned char c : s) {
        if (c == '"') o += "\\\"";
        else if (c == '\\') o += "\\\\";
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else if (c == '<') o += "\\u003c";
        else if (c < 0x20) { snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    o += "\"";
    return o;
}
static void collect_scripts(const string& html, const string& base, int gen, vector<JsScript>& out) {
    string low = lower(html);
    size_t total = 0;
    for (size_t p = 0; p < html.size() && out.size() < 40;) {
        p = low.find("<script", p);
        if (p == string::npos) break;
        size_t gt = html.find('>', p);
        if (gt == string::npos) break;
        string open = html.substr(p, gt - p);
        string type = lower(attr_value(open, "type"));
        size_t body_b = gt + 1;
        size_t body_e = low.find("</script", body_b);
        if (body_e == string::npos) break;
        string code = html.substr(body_b, body_e - body_b);
        bool js_type = type.empty() || type.find("javascript") != string::npos || type.find("ecmascript") != string::npos;
        bool is_module = type == "module", is_imap = type == "importmap";
        { string lo = lower(open); size_t nm = lo.find("nomodule");   // a module-capable browser skips <script nomodule>
          if (nm != string::npos && nm > 0 && isspace((unsigned char)lo[nm - 1]) && (nm + 8 >= lo.size() || isspace((unsigned char)lo[nm + 8]) || lo[nm + 8] == '=' || lo[nm + 8] == '/')) js_type = false; }
        if (js_type || is_module || is_imap) {
            string src = attr_value(open, "src"), code2;
            string name = src.empty() ? ("inline-" + std::to_string(out.size() + 1)) : src;
            if (src.empty() && is_module) name = base + "#module-" + std::to_string(out.size() + 1);   // unique registry key; the base URL part resolves imports
            if (src.empty() && is_imap) name = "importmap";
            if (!src.empty()) {
                string url = resolve_url(base, src), fetched;
                name = url;
                bool lb_skip = url.find("googletagmanager.com") != string::npos || url.find("google-analytics.com") != string::npos ||
                    url.find("doubleclick.net") != string::npos || url.find("googlesyndication.com") != string::npos ||
                    url.find("facebook.com/tr") != string::npos || url.find("connect.facebook.net") != string::npos ||
                    url.find("analytics.tiktok.com") != string::npos || url.find("hotjar") != string::npos ||
                    url.find("mixpanel.com") != string::npos || url.find("segment.io") != string::npos || url.find("segment.com") != string::npos ||
                    url.find("amplitude.com") != string::npos || url.find("clarity.ms") != string::npos || url.find("bat.bing.com") != string::npos ||
                    url.find("adsbygoogle") != string::npos || url.find("amazon-adsystem.com") != string::npos || url.find("criteo.") != string::npos ||
                    url.find("taboola.com") != string::npos || url.find("outbrain.com") != string::npos ||
                    url.find("apollo.archive.org") != string::npos ||
                    url.find("webcomponents-bundle") != string::npos || url.find("webcomponents-loader") != string::npos || url.find("webcomponents-ce") != string::npos || url.find("webcomponents-sd") != string::npos;   // custom elements and shadow DOM are built in here: the polyfills only break things
                if (lb_skip) LOG("[js] skipped tracker %s", url.c_str());
                else if (http_get(url, fetched, nullptr, nullptr, 1024u * 1024, 10, gen)) code2 = fetched;
            } else code2 = code;
            if (code2.size() > 1024 * 1024) code2.resize(1024 * 1024);
            if (code2.find_first_not_of(" \t\r\n") != string::npos && total + code2.size() <= 2048 * 1024) {
                total += code2.size();
                out.push_back(JsScript{code2, name, is_imap ? 2 : (is_module ? 1 : 0)});
            }
        }
        size_t cg = html.find('>', body_e);
        p = cg == string::npos ? html.size() : cg + 1;
    }
}
struct JsElSnap { string tag, id, cls, text; vector<std::pair<string, string>> attrs; int parent = -1; vector<int> kids; };
// Every attribute name used anywhere in the page's markup. litehtml's get_attr() answers for any name, but it can't
// list them, so the DOM snapshot asks for these too (web components live on attributes like heading="", slot="").
static vector<string> g_js_attr_names;
static vector<string> g_js_page_styles;   // the page's own inline <style> text: litehtml swallows it, so the JS DOM never sees it
static void js_collect_page_styles(const string& html) {
    g_js_page_styles.clear();
    string lo = html; for (auto& c : lo) c = (char)tolower((unsigned char)c);
    for (size_t sp = 0;;) {   // blank out <script> bodies: a "<style>" inside a JS string is not a stylesheet
        size_t a = lo.find("<script", sp); if (a == string::npos) break;
        size_t gt = lo.find('>', a); if (gt == string::npos) break;
        size_t e = lo.find("</script", gt); if (e == string::npos) e = lo.size();
        for (size_t k = gt + 1; k < e; k++) lo[k] = ' ';
        sp = e;
    }
    size_t pos = 0, total = 0;
    while (g_js_page_styles.size() < 60 && total < 1500000) {
        size_t a = lo.find("<style", pos); if (a == string::npos) break;
        char nx = a + 6 < lo.size() ? lo[a + 6] : '>';
        size_t gt = lo.find('>', a); if (gt == string::npos) break;
        if (!(nx == '>' || isspace((unsigned char)nx))) { pos = a + 6; continue; }
        size_t e = lo.find("</style", gt); if (e == string::npos) break;
        string open = lo.substr(a, gt - a);
        bool skip = open.find("print") != string::npos || (open.find("type=") != string::npos && open.find("text/css") == string::npos);
        if (!skip) { g_js_page_styles.push_back(html.substr(gt + 1, e - gt - 1)); total += e - gt; }
        pos = e + 7;
    }
}
static void js_collect_attr_names(const string& html) {
    g_js_attr_names.clear();
    std::set<string> seen;
    size_t i = 0, n = html.size();
    while (i < n && seen.size() < 400) {
        size_t lt = html.find('<', i); if (lt == string::npos || lt + 1 >= n) break;
        i = lt + 1;
        if (!isalpha((unsigned char)html[i])) continue;
        while (i < n && !isspace((unsigned char)html[i]) && html[i] != '>' && html[i] != '/') i++;   // tag name
        while (i < n && html[i] != '>') {
            while (i < n && (isspace((unsigned char)html[i]) || html[i] == '/')) i++;
            size_t st = i;
            while (i < n && !isspace((unsigned char)html[i]) && html[i] != '=' && html[i] != '>' && html[i] != '/') i++;
            if (i > st) { string nm = html.substr(st, i - st); for (auto& c : nm) c = (char)tolower((unsigned char)c); if (nm.size() < 60) seen.insert(nm); }
            while (i < n && isspace((unsigned char)html[i])) i++;
            if (i < n && html[i] == '=') {
                i++; while (i < n && isspace((unsigned char)html[i])) i++;
                if (i < n && (html[i] == '"' || html[i] == '\'')) { char q = html[i++]; while (i < n && html[i] != q) i++; if (i < n) i++; }
                else while (i < n && !isspace((unsigned char)html[i]) && html[i] != '>') i++;
            }
        }
    }
    for (auto& nm : seen) g_js_attr_names.push_back(nm);
}
static string js_elements_js(litehtml::document::ptr doc) {
    vector<JsElSnap> els;
    auto walk = [&](auto&& self, const litehtml::element::ptr& el, int parent) -> void {
        if (!el || els.size() >= 40000) return;
        int idx = (int)els.size();
        JsElSnap e; e.parent = parent;
        const char* tn = el->get_tagName(); e.tag = (tn && *tn) ? tn : "#text";
        static const char* AN[] = {"id", "class", "style", "onclick", "onchange", "onsubmit", "oninput", "onfocus", "onblur", "onmouseover", "onmouseout", "onmouseenter", "onmouseleave", "onkeydown", "onkeypress", "onkeyup", "onload", "onerror", "onscroll", "onsearch", "onselect", "ontoggle", "oninvalid", "onreset", "onbeforeinput", "onpointerdown", "onpointerup", "ontouchstart", "ontouchend", "onanimationstart", "onanimationend", "ontransitionend", "checked", "selected", "disabled", "hidden", "readonly", "required", "multiple", "autofocus", "novalidate", "formnovalidate", "href", "src", "action", "method", "name", "type", "value", "title", "alt", "placeholder", "rel", "target", "role", "for", "colspan", "rowspan", "span", "scope", "headers", "abbr", "lang", "dir", "tabindex", "accesskey", "contenteditable", "draggable", "spellcheck", "translate", "inputmode", "enterkeyhint", "nonce", "slot", "inert", "charset", "content", "http-equiv", "media", "sizes", "srcset", "imagesrcset", "hreflang", "ping", "download", "crossorigin", "referrerpolicy", "integrity", "loading", "decoding", "fetchpriority", "as", "poster", "preload", "autoplay", "controls", "loop", "muted", "playsinline", "kind", "srclang", "label", "default", "usemap", "ismap", "accept", "accept-charset", "autocomplete", "autocapitalize", "formaction", "formenctype", "formmethod", "formtarget", "minlength", "maxlength", "min", "max", "step", "pattern", "list", "wrap", "cols", "rows", "dirname", "capture", "low", "high", "optimum", "datetime", "cite", "open", "reversed", "start", "width", "height", "align", "valign", "bgcolor", "border", "cellpadding", "cellspacing", "frameborder", "marginheight", "marginwidth", "scrolling", "allow", "allowfullscreen", "sandbox", "srcdoc", "color", "aria-label", "aria-labelledby", "aria-describedby", "aria-controls", "aria-expanded", "aria-haspopup", "aria-hidden", "aria-selected", "aria-checked", "aria-disabled", "aria-current", "aria-live", "aria-atomic", "aria-busy", "aria-pressed", "aria-required", "aria-invalid", "aria-valuemin", "aria-valuemax", "aria-valuenow", "aria-keyshortcuts", "aria-roledescription", "data-id", "data-name", "data-url", "data-href", "data-src", "data-target", "data-toggle", "data-dismiss", "data-value", "data-type", "data-action", "data-page", "data-index", "data-key", "data-role", "data-state", "data-filter", "data-sort", "data-search", "data-original", "data-remote", "data-trigger", "data-placement", "data-container", "data-content", "data-html", "data-offset", "data-slide", "data-slide-to", "data-ride", "data-interval", "data-pause", "data-backdrop", "data-loading-text", "data-count", "data-total", "data-limit", "data-order", "data-format", "data-date", "data-min", "data-max", "data-step", "data-theme", "data-mode", "data-view", "data-layout", "data-template", "data-source", "data-category", "data-tag", "data-label", "data-title", "data-text"};
        for (auto* a : AN) { const char* v = el->get_attr(a); if (v) e.attrs.push_back({a, v}); }
        for (auto& a : g_js_attr_names) {
            bool dup = false; for (auto& kv : e.attrs) if (kv.first == a) { dup = true; break; }
            if (dup) continue;
            const char* v = el->get_attr(a.c_str()); if (v) e.attrs.push_back({a, v});
        }
        for (auto& kv : e.attrs) { if (kv.first == "id") e.id = kv.second; if (kv.first == "class") e.cls = kv.second; }
        string t; el->get_text(t); e.text = t.substr(0, 2000);
        els.push_back(e);
        auto kids = el->children();
        for (auto& c : kids) {
            int before = (int)els.size();
            self(self, c, idx);
            if ((int)els.size() > before) els[idx].kids.push_back(before);
        }
    };
    if (doc && doc->root()) walk(walk, doc->root(), -1);
    string o = "globalThis.__LB_EL__=[";
    for (size_t i = 0; i < els.size(); i++) {
        if (i) o += ",";
        o += "{\"tag\":" + js_quote(els[i].tag) + ",\"id\":" + js_quote(els[i].id) + ",\"className\":" + js_quote(els[i].cls) +
             ",\"textContent\":" + js_quote(els[i].text) + ",\"parent\":" + std::to_string(els[i].parent) + ",\"kids\":[";
        for (size_t k = 0; k < els[i].kids.size(); k++) { if (k) o += ","; o += std::to_string(els[i].kids[k]); }
        o += "],\"attrs\":{";
        for (size_t k = 0; k < els[i].attrs.size(); k++) { if (k) o += ","; o += js_quote(els[i].attrs[k].first) + ":" + js_quote(els[i].attrs[k].second); }
        o += "}}";
    }
    o += "];\n";
    return o;
}
static const char* JS_BOOTSTRAP = R"LBJS(
globalThis.__LB_NAV__ = "";
globalThis.__LB_DIRTY__ = 0;
(function(){
  var EL = globalThis.__LB_EL__ || [];
  var listeners = {document:{}, window:{}};
  var CE = {defs:{}, n:0, list:[], sched:false, pending:null, tags:new Map(), waiters:{}};   // custom elements registry
  var SLOTCTX = [], LBTAGPROTO = {};
  function lbLightTree(){ var out = [0]; (function rec(j){ (EL[j].kids||[]).forEach(function(k){ out.push(k); rec(k); }); })(0); return out; }
  function descendants(i){ var out=[]; (function rec(j){ (EL[j].kids||[]).forEach(function(k){ out.push(k); rec(k); }); })(i); return out; }
  var MUT = 0, SERMUT = 0, RECTMUT = 0;   // DOM mutations so far / at the last serialization / that the current layout rectangles correspond to
  function markDirty(){ MUT++; globalThis.__LB_DIRTY__ = 1; if(CE.n) lbCESchedule(); }
  function syncFields(s){ s.id = s.attrs.id || ""; s.className = s.attrs.class || ""; }
  function computeText(i, d){
    var s = EL[i]; if(!s || (d || 0) > 200) return "";
    if(s.tag === "#text" || !s.tag) return s._own !== undefined ? s._own : (s.textContent || "");
    if(s.tag === "#comment") return (d || 0) === 0 ? (s._own !== undefined ? s._own : (s.textContent || "")) : "";   // a comment's own data, but never part of its parent's textContent
    if(s._own !== undefined){ var t = s._own; (s.kids || []).forEach(function(k){ t += computeText(k, (d || 0) + 1); }); return t; }
    return s.textContent || "";
  }
  function ownText(s){
    if(s._own !== undefined) return s._own;
    var t = s.textContent || "";
    (s.kids || []).forEach(function(k){ var c = EL[k]; if(!c || c.tag === "#text" || c.tag === "#comment" || !c.tag) return; var ct = computeText(k, 0); if(ct){ var p = t.indexOf(ct); if(p >= 0) t = t.slice(0, p) + " " + t.slice(p + ct.length); } });
    return t;
  }
  function materialize(i){ var s = EL[i]; if(s && s._own === undefined) s._own = ownText(s); }
  function materializeChain(i){ var chain = [], p = i; while(p >= 0){ chain.push(p); p = EL[p].parent; } for(var k = chain.length - 1; k >= 0; k--) materialize(chain[k]); }
  function isAnc(a, b){ var p = b; while(p >= 0){ if(p === a) return true; p = EL[p].parent; } return false; }
  function addKid(parentI, childI){
    if(isAnc(childI, parentI)) return false;
    materializeChain(parentI);
    EL[parentI].kids.push(childI); EL[childI].parent = parentI; return true;
  }
  function detach(i){
    var s = EL[i]; if(!s || s.parent < 0) return;
    var p = EL[s.parent];
    if(p){ materializeChain(s.parent); var k = p.kids.indexOf(i); if(k >= 0) p.kids.splice(k, 1); }
    s.parent = -1;
  }
  function newNode(tag, text){
    if(EL.length >= 60000) return -1;
    EL.push({tag:tag, id:"", className:"", textContent:text || "", _own:text || "", parent:-1, kids:[], attrs:{}});
    return EL.length - 1;
  }
  function styleMap(s){
    if(!s._smap){
      s._smap = {};
      String(s.attrs.style || "").split(";").forEach(function(d){ var p = d.indexOf(":"); if(p > 0) s._smap[d.slice(0, p).trim().toLowerCase()] = d.slice(p + 1).trim(); });
    }
    return s._smap;
  }
  function syncStyle(s){
    var parts = [], m = styleMap(s), k;
    for(k in m) parts.push(k + ":" + m[k]);
    if(parts.length) s.attrs.style = parts.join(";"); else delete s.attrs.style;
  }
  function kebab(p){ return String(p).replace(/[A-Z]/g, function(c){ return "-" + c.toLowerCase(); }); }
  function escText(v){ return String(v).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;"); }
  function escAttr(v){ return escText(v).replace(/"/g, "&quot;"); }
  function decEnt(t){
    return String(t).replace(/&#x([0-9a-fA-F]+);/g, function(m, n){ return String.fromCharCode(parseInt(n, 16)); })
      .replace(/&#(\d+);/g, function(m, n){ return String.fromCharCode(+n); })
      .replace(/&nbsp;/g, "\u00a0").replace(/&lt;/g, "<").replace(/&gt;/g, ">").replace(/&quot;/g, '"').replace(/&#39;|&apos;/g, "'").replace(/&amp;/g, "&");
  }
  var VOID = {area:1, base:1, br:1, col:1, embed:1, hr:1, img:1, input:1, link:1, meta:1, param:1, source:1, track:1, wbr:1};

  // ---- CSS for litehtml. Shadow-DOM components are flattened into one global document, so their stylesheets are rewritten
  // for an engine without :host, ::slotted or var(): and rules it can never use are dropped to keep matching cheap.
  var LBVARS = {};
  function lbCollectVars(){
    LBVARS = {};
    function scan(t){
      t = t.replace(/\/\*[\s\S]*?\*\//g, "");
      var re = /(--[\w-]+)\s*:\s*([^;{}]+)/g, m;
      while((m = re.exec(t)) !== null){ var v = m[2].trim(); if(v && v.indexOf("data:") < 0) LBVARS[m[1]] = v; }
    }
    (globalThis.__LB_PAGE_STYLES || []).forEach(scan);
    lbEachEl(0, function(k, q){ if(q.tag === "style") scan(computeText(k, 0)); });
  }
  function lbPageStyleHtml(){
    return (globalThis.__LB_PAGE_STYLES || []).map(function(t){
      var d = /var\(|:root|flex|grid/.test(t) ? lbCssDiet(t, null) : t;
      return d ? "<style>" + d.replace(/<\/(style)/gi, "<\\/$1") + "</style>" : "";
    }).join("\n");
  }
  function lbVarSubst(v){
    for(var pass = 0; pass < 4 && v.indexOf("var(") >= 0; pass++){
      v = v.replace(/var\(\s*(--[\w-]+)\s*(?:,((?:[^()]|\([^()]*\))*))?\)/g, function(m, name, fb){
        if(LBVARS[name] !== undefined) return LBVARS[name];
        return fb !== undefined ? fb.trim() : "";
      });
    }
    return v;
  }
  function lbHostSel(pre, host){
    if(/:host-context|::part\(|:defined/.test(pre)) return null;
    if(!/:host|::slotted/.test(pre)) return pre;
    if(!host) return null;
    pre = pre.replace(/:host\(((?:[^()]|\([^()]*\))*)\)/g, host + "$1").replace(/:host(?![\w-])/g, host);
    pre = pre.replace(/(^|[\s,>+~])::slotted\(((?:[^()]|\([^()]*\))*)\)/g, function(m, lead, x){ return (lead === "" || lead === ",") ? lead + host + " " + x : lead + x; });
    return pre;
  }

  // litehtml has no flexbox or grid, so rows/carousels/tile grids would draw as one tall column of blocks. Translate the common
  // cases: a flex/grid container becomes a block whose children are inline-blocks (they flow side by side and wrap); a no-wrap
  // scroller becomes one clipped row; column flex stays stacked; flex-basis and grid track counts become widths.
  function lbSplitDecls(body){
    var out = [], re = /\s*([\w-]+)\s*:\s*((?:[^;()"']|\((?:[^()]|\([^()]*\))*\)|"[^"]*"|'[^']*')+?)\s*(?:;|$)/g, m;
    while((m = re.exec(body)) !== null){ if(m[0].length === 0){ re.lastIndex++; continue; } out.push([m[1].toLowerCase(), m[2].trim()]); }
    return out;
  }
  function lbLayoutRule(sel, body){
    if(!/(^|[;{\s])(display\s*:\s*(inline-)?(flex|grid)|display\s*:\s*contents|flex(-basis)?\s*:|flex-(direction|wrap|grow|shrink)\s*:|grid-template|gap\s*:|justify-content|align-items|align-self|order\s*:)/i.test(body)) return null;
    var decls = lbSplitDecls(body), D = {};
    decls.forEach(function(d){ D[d[0]] = d[1].replace(/\s*!important/i, ""); });
    var disp = (D.display || "").toLowerCase(), isFlex = /^(inline-)?flex$/.test(disp), isGrid = /^(inline-)?grid$/.test(disp), isCont = disp === "contents";
    var DROP = /^(flex|flex-(direction|wrap|flow|grow|shrink|basis)|justify-(content|items|self)|align-(items|content|self)|place-(items|content|self)|order|gap|row-gap|column-gap|grid|grid-[\w-]+)$/;
    var kept = [];
    decls.forEach(function(d){ if(d[0] === "display"){ var v = d[1].replace(/\s*!important/i, "").toLowerCase(); kept.push(["display", /^inline-(flex|grid)$/.test(v) ? "inline-block" : (/^(flex|grid|contents)$/.test(v) ? "block" : d[1])]); } else if(!DROP.test(d[0])) kept.push(d); });
    var extra = [];
    if(isFlex || isGrid){
      var col = isFlex && /^column/.test(D["flex-direction"] || (D["flex-flow"] || "")), wrap = /wrap/.test(D["flex-wrap"] || D["flex-flow"] || "");
      var ov = (D["overflow-x"] || D.overflow || "").toLowerCase(), scroller = isFlex && !col && !wrap && /auto|scroll|hidden/.test(ov);
      var kid = col ? ["display:block"] : ["display:inline-block", "vertical-align:" + (/center/.test(D["align-items"] || "") ? "middle" : "top")];
      var gap = parseFloat(D["column-gap"] || D.gap || "0") || 0, rgap = parseFloat(D["row-gap"] || (D.gap || "").split(/\s+/)[0] || "0") || 0;
      if(!col && gap) kid.push("margin-right:" + gap + "px");
      if(rgap) kid.push("margin-bottom:" + rgap + "px");
      if(isGrid){
        var gt = (D["grid-template-columns"] || ""), mm = /minmax\(\s*(\d+(?:\.\d+)?)px/.exec(gt), rp = /repeat\(\s*(\d+)\s*,/.exec(gt);
        var n = rp ? parseInt(rp[1], 10) : (!/repeat|auto/.test(gt) && gt ? gt.trim().split(/\s+/).length : 0);
        if(mm) kid.push("width:" + mm[1] + "px"); else if(n > 1) kid.push("width:" + Math.max(10, Math.floor(100 / n) - 2) + "%");
      }
      if(scroller){ kept.push(["white-space", "nowrap"]); kept.push(["overflow", "hidden"]); kid.push("white-space:normal"); }
      var jc = D["justify-content"] || ""; if(/center/.test(jc)) kept.push(["text-align", "center"]); else if(/flex-end|end|right/.test(jc)) kept.push(["text-align", "right"]);
      var sels = sel.split(",").map(function(x){ return x.trim(); }).filter(function(x){ return x && !/::|:(before|after)\b/.test(x); });
      if(sels.length) extra.push(sels.map(function(x){ return x + " > *"; }).join(",") + "{" + kid.join(";") + "}");
    }
    // a flex item's size: flex-basis / flex: 0 0 200px  ->  width
    var fb = D["flex-basis"], fx = D.flex;
    if(!fb && fx){ var t = fx.trim().split(/\s+/); var last = t[t.length - 1]; if(t.length >= 2 && /^\d*\.?\d+(px|%|em|rem)$/.test(last)) fb = last; else if(t.length === 1 && /^\d*\.?\d+(px|%|em|rem)$/.test(last)) fb = last; }
    if(fb && /^\d*\.?\d+(px|%|em|rem)$/.test(fb) && !D.width && !isFlex && !isGrid){ kept.push(["width", fb]); }
    return {body: kept.map(function(d){ return d[0] + ":" + d[1]; }).join(";"), extra: extra};
  }
  function lbCssDiet(css, host, nested){
    try{
      if(!nested){ css = css.replace(/\/\*[\s\S]*?\*\//g, ""); css = lbVarSubst(css).replace(/--[\w-]+\s*:[^;{}]*;?/g, ""); }
      var out = [], i = 0, n = css.length, c, q, d;
      while(i < n){
        while(i < n && /\s/.test(css.charAt(i))) i++;
        if(i >= n) break;
        var st = i, par = 0; q = null;
        while(i < n){ c = css.charAt(i); if(q){ if(c === "\\") i++; else if(c === q) q = null; } else if(c === '"' || c === "'") q = c; else if(c === "(") par++; else if(c === ")") par--; else if(par <= 0 && (c === "{" || c === ";")) break; i++; }
        var pre = css.slice(st, i).trim();
        if(css.charAt(i) === ";"){ i++; continue; }          // @import/@charset/@namespace: litehtml does not need them here
        if(i >= n) break;
        var bs = i; d = 0; q = null;
        while(i < n){ c = css.charAt(i); if(q){ if(c === "\\") i++; else if(c === q) q = null; } else if(c === '"' || c === "'") q = c; else if(c === "{") d++; else if(c === "}"){ d--; if(d === 0){ i++; break; } } i++; }
        var body = css.slice(bs + 1, i - 1);
        if(pre.charAt(0) === "@"){
          if(/^@media/i.test(pre)){ var inner = lbCssDiet(body, host, true); if(inner) out.push(pre + "{" + inner + "}"); }
        } else {
          var sel = lbHostSel(pre, host);
          if(sel !== null && body.trim()){
            var lr = null; try{ lr = lbLayoutRule(sel, body); }catch(e){ lr = null; }
            if(lr){ if(lr.body) out.push(sel + "{" + lr.body + "}"); lr.extra.forEach(function(x){ out.push(x); }); }
            else out.push(sel + "{" + body.trim() + "}");
          }
        }
      }
      return out.join("\n");
    }catch(e){ return css; }
  }
  var LBEMITCSS = [];
  var SERMODE = false, SERN = 0, STYSEEN = {}, STYBYTES = 0, STYDUP = 0, STYOVER = 0;
  function serNode(i, d){
    var s = EL[i]; if(!s || (d || 0) > 200) return "";
    if(++SERN > 80000) return "";   // runaway/cyclic slot assignment guard
    if(s.tag === "#text" || !s.tag) return escText(s._own !== undefined ? s._own : (s.textContent || ""));
    if(s.tag === "#comment") return "<!--" + escText(s._own !== undefined ? s._own : (s.textContent || "")) + "-->";
    if(s.tag === "#frag") return (s.kids || []).map(function(k){ return serNode(k, (d || 0) + 1); }).join("");
    var tag = s.tag.toLowerCase(), h = "<" + tag, a;
    for(a in s.attrs) if(a !== "data-lb-el") h += " " + a + '="' + escAttr(s.attrs[a]) + '"';
    h += ' data-lb-el="' + i + '"';
    h += ">";
    if(VOID[tag]) return h;
    if(tag === "style"){
      var hostTag = SLOTCTX.length ? EL[SLOTCTX[SLOTCTX.length - 1]].tag : null;
      var stx = lbCssDiet(computeText(i, 0), hostTag);
      if(!stx) return "";
      if(SERMODE){                                                    // only when drawing the page, never for a script's own innerHTML/outerHTML
        var skey = (hostTag || "") + "\n" + stx;
        if(STYSEEN[skey] !== undefined){ STYDUP++; return ""; }       // the same component CSS is repeated per instance; the cascade is global anyway
        STYSEEN[skey] = 1; STYBYTES += stx.length; if(LBEMITCSS.length < 400) LBEMITCSS.push(stx);
        if(STYBYTES > 420000){ STYOVER++; return ""; }                // keep litehtml's style matching affordable on a handheld
      }
      return h + stx.replace(/<\/(style)/gi, "<\\/$1") + "</style>";
    }
    if(tag === "script") return "";   // scripts already ran; litehtml has nothing to do with them
    if(tag === "style" || tag === "script") return h + computeText(i, 0).replace(/<\/(style|script)/gi, "<\\/$1") + "</" + tag + ">";   // raw-text elements: never entity-escape (CSS "a > b" must stay intact)
    if(tag === "noscript") return "";
    if(tag === "template") return h.slice(0, -1) + ' style="display:none"></template>';
    if(s._shadow >= 0){
      SLOTCTX.push(i);
      var shs = (EL[s._shadow].kids || []).map(function(k){ return serNode(k, (d || 0) + 1); }).join("");
      SLOTCTX.pop();
      return h + shs + "</" + tag + ">";
    }
    if(tag === "slot" && SLOTCTX.length){
      var hostI = SLOTCTX[SLOTCTX.length - 1], snm = s.attrs.name || "";
      var asg = (EL[hostI].kids || []).filter(function(k){ var c = EL[k]; if(c.tag === "#comment" || c.tag === "#frag") return false; if(c.tag === "#text") return snm === ""; return (c.attrs.slot || "") === snm; });
      var inner;
      if(asg.length){ var sv = SLOTCTX.pop(); inner = asg.map(function(k){ return serNode(k, (d || 0) + 1); }).join(""); SLOTCTX.push(sv); }
      else inner = (s.kids || []).map(function(k){ return serNode(k, (d || 0) + 1); }).join("");
      return inner;                                                   // no wrapper: slotted items must be direct children of the flowing parent
    }
    var hasText = (s.kids || []).some(function(k){ return EL[k] && EL[k].tag === "#text"; });
    return h + (hasText ? "" : escText(ownText(s))) + (s.kids || []).map(function(k){ return serNode(k, (d || 0) + 1); }).join("") + "</" + tag + ">";
  }
  globalThis.__lb_serialize = function(){ SERMUT = MUT; LBEMITCSS = []; SERMODE = true; try{ return lbSerializePage(); } finally { SERMODE = false; } };
  function lbSerializePage(){ SERN = 0; STYSEEN = {}; STYBYTES = 0; STYDUP = 0; STYOVER = 0; lbCollectVars(); if(!EL.length) return ""; var h = "<!DOCTYPE html>\n" + serNode(0, 0); var pst = lbPageStyleHtml(); if(pst) h = h.replace(/<head[^>]*>/i, function(m){ return m + pst; }); globalThis.console.log("serialize: nodes=" + SERN + " bytes=" + h.length + " duplicateStylesDropped=" + STYDUP + " styleBytesKept=" + STYBYTES + " stylesOverBudget=" + STYOVER); return h.length > 2000000 ? "" : h; }
  function parseInto(parentI, html){
    var stack = [parentI];
    var re = /<!--[\s\S]*?-->|<[^>]+>|[^<]+/g, m;
    while((m = re.exec(html)) !== null){
      if(EL.length >= 60000) break;
      var tok = m[0], cur = stack[stack.length - 1];
      if(tok[0] !== "<"){
        var ti = newNode("#text", decEnt(tok)); if(ti >= 0) addKid(cur, ti);
      } else if(tok[1] === "!"){
        if(tok.slice(0, 4) === "<!--"){ var ci = newNode("#comment", tok.slice(4, tok.length >= 7 && tok.slice(-3) === "-->" ? -3 : undefined)); if(ci >= 0) addKid(cur, ci); }
        continue;
      } else if(tok[1] === "?"){
        var pci = newNode("#comment", tok.slice(1, -1)); if(pci >= 0) addKid(cur, pci);
      } else if(tok[1] === "/"){
        var cn = tok.slice(2).replace(/[^A-Za-z0-9-]/g, "").toLowerCase(), k;
        for(k = stack.length - 1; k > 0; k--){ var tg2 = EL[stack[k]]._tpl !== undefined ? "template" : EL[stack[k]].tag; if(tg2 === cn){ stack.length = k; break; } }
      } else {
        var inner = tok.slice(1, -1), mm = inner.match(/^([A-Za-z][A-Za-z0-9-]*)([\s\S]*)$/);
        if(!mm) continue;
        var tag = mm[1].toLowerCase(), ni = newNode(tag, "");
        if(ni < 0) break;
        var ns = EL[ni];
        var are = /([^\s"'<>\/=]+)(?:\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s"'`>]+)))?/g, am;
        while((am = are.exec(mm[2])) !== null){ var an = am[1].toLowerCase(); if(an) ns.attrs[an] = decEnt(am[2] !== undefined ? am[2] : (am[3] !== undefined ? am[3] : (am[4] !== undefined ? am[4] : ""))); }
        syncFields(ns); addKid(cur, ni);
        if(!VOID[tag] && !/\/\s*$/.test(inner)) stack.push(tag === "template" ? tplContent(ni) : ni);
      }
    }
  }
  var NP = {}, TXT = {};   // every wrapper shares these: one set of closures instead of ~100 per node (~22 KB each)
  (function(){
    Object.assign(NP, {
      getAttribute:function(n){ var i=this._i, s=EL[i], o=this; n = String(n).toLowerCase(); var v = s.attrs[n]; return v === undefined ? null : v; },
      setAttribute:function(n, v){ var i=this._i, s=EL[i], o=this; n = String(n).toLowerCase(); var ov = s.attrs[n]; s.attrs[n] = String(v); syncFields(s); if(n === "style") delete s._smap; markDirty(); if(s._up) lbAttr(i, n, ov === undefined ? null : ov, String(v)); },
      removeAttribute:function(n){ var i=this._i, s=EL[i], o=this; n = String(n).toLowerCase(); var ov = s.attrs[n]; delete s.attrs[n]; syncFields(s); if(n === "style") delete s._smap; markDirty(); if(s._up && ov !== undefined) lbAttr(i, n, ov, null); },
      hasAttribute:function(n){ var i=this._i, s=EL[i], o=this; return s.attrs[String(n).toLowerCase()] !== undefined; },
      toggleAttribute:function(n, f){ var i=this._i, s=EL[i], o=this; n = String(n).toLowerCase(); var has = s.attrs[n] !== undefined; if(f === undefined) f = !has; if(f && !has){ s.attrs[n] = ""; markDirty(); if(s._up) lbAttr(i, n, null, ""); } else if(!f && has){ var ov2 = s.attrs[n]; delete s.attrs[n]; markDirty(); if(s._up) lbAttr(i, n, ov2, null); } return !!f; },
      appendChild:function(c){ var i=this._i, s=EL[i], o=this; if(!c || c._i === undefined) return c; if(EL[c._i].tag === "#frag"){ lbMoveKids(c._i, i, -1); markDirty(); return c; } detach(c._i); addKid(i, c._i); markDirty(); return c; },
      insertBefore:function(c, ref){ var i=this._i, s=EL[i], o=this;
        if(!c || c._i === undefined) return c;
        if(EL[c._i].tag === "#frag"){ lbMoveKids(c._i, i, ref && ref._i !== undefined ? s.kids.indexOf(ref._i) : -1); markDirty(); return c; }
        detach(c._i); materializeChain(i);
        var at = ref && ref._i !== undefined ? s.kids.indexOf(ref._i) : -1;
        if(at < 0) s.kids.push(c._i); else s.kids.splice(at, 0, c._i);
        EL[c._i].parent = i; markDirty(); return c;
      },
      removeChild:function(c){ var i=this._i, s=EL[i], o=this; if(!c || c._i === undefined || EL[c._i].parent !== i) throw new Error("not a child"); detach(c._i); markDirty(); return c; },
      replaceChild:function(c, old){ var i=this._i, s=EL[i], o=this;
        if(!old || old._i === undefined) return old;
        var at = s.kids.indexOf(old._i);
        if(c && c._i !== undefined) detach(c._i);
        detach(old._i); materializeChain(i);
        if(c && c._i !== undefined && !isAnc(c._i, i)){
          if(at < 0 || at > s.kids.length) s.kids.push(c._i); else s.kids.splice(at, 0, c._i);
          EL[c._i].parent = i;
        }
        markDirty(); return old;
      },
      remove:function(){ var i=this._i, s=EL[i], o=this; detach(i); markDirty(); },
      append:function(){ var i=this._i, s=EL[i], o=this;
        for(var a = 0; a < arguments.length; a++){
          var x = arguments[a];
          if(typeof x === "string"){ var ti = newNode("#text", x); if(ti >= 0) addKid(i, ti); }
          else if(x && x._i !== undefined){ if(EL[x._i].tag === "#frag") lbMoveKids(x._i, i, -1); else { detach(x._i); addKid(i, x._i); } }
        }
        markDirty();
      },
      querySelector:function(sel){ var i=this._i, s=EL[i], o=this; var r = queryAll(sel, this._i); return r.length ? r[0] : null; },
      querySelectorAll:function(sel){ var i=this._i, s=EL[i], o=this; return queryAll(sel, this._i); },
      getElementsByTagName:function(t){ var i=this._i, s=EL[i], o=this; var self = this; return descendants(self._i).filter(function(j){ return !t || t === "*" || EL[j].tag.toLowerCase() === String(t).toLowerCase(); }).map(wrap); },
      getElementsByClassName:function(c){ var i=this._i, s=EL[i], o=this; var self = this, want = String(c).split(/\s+/)[0]; return descendants(self._i).filter(function(j){ return (" " + (EL[j].className || "") + " ").indexOf(" " + want + " ") >= 0; }).map(wrap); },
      addEventListener:function(t, f){ var i=this._i, s=EL[i], o=this; (s._ls = s._ls || {})[t] = s._ls[t] || []; if(typeof f === "function" || (f && typeof f.handleEvent === "function")) s._ls[t].push(f); },
      removeEventListener:function(t, f){ var i=this._i, s=EL[i], o=this; var a = s._ls && s._ls[String(t)]; if(a){ var p = a.indexOf(f); if(p >= 0) a.splice(p, 1); } },
      focus:function(){ var i=this._i, s=EL[i], o=this;}, blur:function(){ var i=this._i, s=EL[i], o=this;}, click:function(){ var i=this._i, s=EL[i], o=this; globalThis.__lb_click(i); }
    });
    Object.defineProperty(NP, "tagName", {get:function(){ var i=this._i, s=EL[i], o=this; return (s.tag || "").toUpperCase(); }, enumerable:true});
    Object.defineProperty(NP, "nodeName", {get:function(){ var i=this._i, s=EL[i], o=this; return (s.tag || "").toUpperCase(); }, enumerable:true});
    Object.defineProperty(NP, "id", {get:function(){ var i=this._i, s=EL[i], o=this; return s.id || ""; }, set:function(v){ var i=this._i, s=EL[i], o=this; s.id = String(v); if(v) s.attrs.id = String(v); else delete s.attrs.id; markDirty(); }, enumerable:true, configurable:true});
    Object.defineProperty(NP, "className", {get:function(){ var i=this._i, s=EL[i], o=this; return s.className || ""; }, set:function(v){ var i=this._i, s=EL[i], o=this; s.className = String(v); if(v) s.attrs["class"] = String(v); else delete s.attrs["class"]; markDirty(); }, enumerable:true, configurable:true});
    Object.defineProperty(NP, "textContent", {get:function(){ var i=this._i, s=EL[i], o=this; return computeText(i, 0); }, set:function(v){ var i=this._i, s=EL[i], o=this; if(s.parent >= 0) materializeChain(s.parent); s._own = String(v); s.kids = []; s.textContent = String(v); markDirty(); }, enumerable:true, configurable:true});
    Object.defineProperty(NP, "innerText", {get:function(){ var i=this._i, s=EL[i], o=this; return computeText(i, 0); }, set:function(v){ var i=this._i, s=EL[i], o=this; o.textContent = String(v); }, enumerable:true, configurable:true});
    Object.defineProperty(NP, "innerHTML", {
      get:function(){ var i=this._i, s=EL[i], o=this; if(s.tag === "template") return (EL[tplContent(i)].kids || []).map(function(k){ return serNode(k, 0); }).join(""); if(!(s.kids || []).length) return escText(s._own !== undefined ? s._own : ownText(s)); return s.kids.map(function(k){ return serNode(k, 0); }).join(""); },
      set:function(v){ var i=this._i, s=EL[i], o=this; if(s.tag === "template"){ var cf = tplContent(i); EL[cf].kids = []; parseInto(cf, String(v)); markDirty(); return; } if(s.parent >= 0) materializeChain(s.parent); s.kids = []; s._own = ""; parseInto(i, String(v)); if(CE.n) lbUpgradeSubtree(i); markDirty(); },
      enumerable:true, configurable:true});
    Object.defineProperty(NP, "outerHTML", {
      get:function(){ var i=this._i, s=EL[i], o=this; return serNode(i, 0); },
      set:function(v){ var i=this._i, s=EL[i], o=this;
        var p = s.parent; if(p < 0) return;
        var pk = EL[p].kids, at = pk.indexOf(i);
        detach(i);
        var fi = newNode("#frag", ""); if(fi < 0) return;
        parseInto(fi, String(v));
        var nk = EL[fi].kids.slice(); EL[fi].kids = [];
        materializeChain(p);
        nk.forEach(function(k){ EL[k].parent = p; });
        pk.splice.apply(pk, [at < 0 ? pk.length : at, 0].concat(nk));
        markDirty();
      },
      enumerable:true, configurable:true});
    Object.defineProperty(NP, "parentNode", {get:function(){ var i=this._i, s=EL[i], o=this; return s.parent >= 0 ? wrap(s.parent) : null; }});
    Object.defineProperty(NP, "parentElement", {get:function(){ var i=this._i, s=EL[i], o=this; return s.parent >= 0 ? wrap(s.parent) : null; }});
    Object.defineProperty(NP, "childNodes", {get:function(){ var i=this._i, s=EL[i], o=this; return (s.kids || []).map(wrap); }});
    Object.defineProperty(NP, "children", {get:function(){ var i=this._i, s=EL[i], o=this; return (s.kids || []).filter(function(k){ return EL[k] && EL[k].tag !== "#text" && EL[k].tag !== "#frag"; }).map(wrap); }});
    Object.defineProperty(NP, "firstChild", {get:function(){ var i=this._i, s=EL[i], o=this; return s.kids && s.kids.length ? wrap(s.kids[0]) : null; }});
    Object.defineProperty(NP, "lastChild", {get:function(){ var i=this._i, s=EL[i], o=this; return s.kids && s.kids.length ? wrap(s.kids[s.kids.length - 1]) : null; }});
    Object.defineProperty(NP, "nextSibling", {get:function(){ var i=this._i, s=EL[i], o=this; if(s.parent < 0) return null; var pk = EL[s.parent].kids, p = pk.indexOf(i); return p >= 0 && p + 1 < pk.length ? wrap(pk[p + 1]) : null; }});
    Object.defineProperty(NP, "previousSibling", {get:function(){ var i=this._i, s=EL[i], o=this; if(s.parent < 0) return null; var pk = EL[s.parent].kids, p = pk.indexOf(i); return p > 0 ? wrap(pk[p - 1]) : null; }});
    Object.defineProperty(NP, "hidden", {get:function(){ var i=this._i, s=EL[i], o=this; return s.attrs.hidden !== undefined; }, set:function(v){ var i=this._i, s=EL[i], o=this; if(v) s.attrs.hidden = ""; else delete s.attrs.hidden; markDirty(); }, enumerable:true, configurable:true});
    Object.defineProperty(NP, "value", {get:function(){ var i=this._i, s=EL[i], o=this; return s.tag === "textarea" ? computeText(i, 0) : (s.attrs.value !== undefined ? s.attrs.value : ""); }, set:function(v){ var i=this._i, s=EL[i], o=this; if(s.tag === "textarea"){ s._own = String(v); s.kids = []; } else s.attrs.value = String(v); markDirty(); }, enumerable:true, configurable:true});
    Object.defineProperty(NP, "checked", {get:function(){ var i=this._i, s=EL[i], o=this; return s.attrs.checked !== undefined; }, set:function(v){ var i=this._i, s=EL[i], o=this; if(v) s.attrs.checked = "checked"; else delete s.attrs.checked; markDirty(); }, enumerable:true, configurable:true});
    ["href", "src", "action", "name", "alt", "placeholder", "type", "title"].forEach(function(p){
      Object.defineProperty(NP, p, {get:function(){ var i=this._i, s=EL[i], o=this; var v = s.attrs[p]; return v === undefined ? "" : v; }, set:function(v){ var i=this._i, s=EL[i], o=this; s.attrs[p] = String(v); markDirty(); }, enumerable:true, configurable:true});
    });
    Object.defineProperty(NP, "classList", {get:function(){ var i=this._i, s=EL[i], o=this; var i=this._i, s=EL[i], o=this; if(s._cl) return s._cl; s._cl = {
      _t:function(){ return (s.className || "").split(/\s+/).filter(Boolean); },
      _save:function(t){ o.className = t.join(" "); },
      add:function(){ var t = this._t(); for(var a = 0; a < arguments.length; a++){ var c = String(arguments[a]); if(c && t.indexOf(c) < 0) t.push(c); } this._save(t); },
      remove:function(){ var rm = []; for(var a = 0; a < arguments.length; a++) rm.push(String(arguments[a])); this._save(this._t().filter(function(c){ return rm.indexOf(c) < 0; })); },
      toggle:function(c, f){ c = String(c); var t = this._t(), has = t.indexOf(c) >= 0, want = f === undefined ? !has : !!f; if(want && !has) t.push(c); if(!want) t = t.filter(function(x){ return x !== c; }); this._save(t); return want; },
      contains:function(c){ return this._t().indexOf(String(c)) >= 0; }
    }; return s._cl; }, configurable:true, enumerable:true});
    Object.defineProperty(NP, "style", {get:function(){ var i=this._i, s=EL[i], o=this; var i=this._i, s=EL[i], o=this; if(s._st) return s._st; s._st = new Proxy({}, {
      get:function(t, p){ if(p === "cssText") return s.attrs.style || ""; if(typeof p !== "string") return undefined; return styleMap(s)[kebab(p)] || ""; },
      set:function(t, p, v){
        if(p === "cssText"){ s.attrs.style = String(v); delete s._smap; markDirty(); return true; }
        if(typeof p !== "string") return true;
        var k = kebab(p), m = styleMap(s);
        if(v === "" || v === null || v === undefined) delete m[k]; else m[k] = String(v);
        syncStyle(s); markDirty(); return true;
      }
    }); return s._st; }, configurable:true, enumerable:true});
    try{ Object.defineProperty(NP, "ownerDocument", {get:function(){ var i=this._i, s=EL[i], o=this; return globalThis.document; }, enumerable:true, configurable:true}); }catch(e){}
    try{ Object.defineProperty(NP, "dataset", {get:function(){ var i=this._i, s=EL[i], o=this;
      if(o._lbds) return o._lbds;
      function dk(p){ return "data-"+String(p).replace(/[A-Z]/g,function(c){ return "-"+c.toLowerCase(); }); }
      o._lbds = new Proxy({}, {
        get:function(t,p){ if(typeof p!=="string") return undefined; var v=s.attrs[dk(p)]; return v===undefined?undefined:v; },
        set:function(t,p,v){ if(typeof p==="string"){ s.attrs[dk(p)]=String(v); markDirty(); } return true; },
        has:function(t,p){ return typeof p==="string" && s.attrs[dk(p)]!==undefined; },
        deleteProperty:function(t,p){ if(typeof p==="string"){ delete s.attrs[dk(p)]; markDirty(); } return true; }
      });
      return o._lbds;
    }, enumerable:true, configurable:true}); }catch(e){}
    NP.getAttributeNames = function(){ var i=this._i, s=EL[i], o=this; return Object.keys(s.attrs); };
    NP.hasAttributes = function(){ var i=this._i, s=EL[i], o=this; return Object.keys(s.attrs).length > 0; };
    try{ Object.defineProperty(NP, "attributes", {get:function(){ var i=this._i, s=EL[i], o=this; return Object.keys(s.attrs).map(function(k){ return {name:k, value:s.attrs[k], nodeName:k, specified:true}; }); }, enumerable:true, configurable:true}); }catch(e){}
    NP.matches = function(sel){ var i=this._i, s=EL[i], o=this; try{ return queryAll(String(sel)).some(function(w){ return w && w._i===i; }); }catch(e){ return false; } };
    NP.closest = function(sel){ var i=this._i, s=EL[i], o=this; var p=i, guard=0; while(p>=0 && guard++<300){ if(matchSimple(p, String(sel))) return wrap(p); p=EL[p].parent; } return null; };
    NP.contains = function(other){ var i=this._i, s=EL[i], o=this; if(!other || other._i===undefined) return false; var p=other._i, guard=0; while(p>=0 && guard++<300){ if(p===i) return true; p=EL[p].parent; } return false; };
    NP.cloneNode = function(deep){ var i=this._i, s=EL[i], o=this;
      function cl(k){
        var src=EL[k], ni=newNode(src.tag, src._own!==undefined?src._own:(src.tag==="#text"||src.tag==="#comment"?src.textContent:""));
        if(ni<0) return -1;
        var ns=EL[ni]; ns.attrs=Object.assign({}, src.attrs); syncFields(ns);
        if(deep) (src.kids||[]).forEach(function(c){ var cn=cl(c); if(cn>=0) addKid(ni,cn); });
        if(deep && src._content !== undefined){ var cc=tplContent(ni); (EL[src._content].kids||[]).forEach(function(c){ var cn3=cl(c); if(cn3>=0) addKid(cc,cn3); }); }
        return ni;
      }
      var r=cl(i); if(r>=0 && CE.n) lbUpgradeSubtree(r); return r>=0?wrap(r):null;
    };
    NP.dispatchEvent = function(ev){ var i=this._i, s=EL[i], o=this; if(!ev || !ev.type) return false; return lbFire(i, ev, ev.bubbles===true); };
    NP.getBoundingClientRect = function(){ var i=this._i, s=EL[i], o=this; return lbRect(i); };
    NP.getClientRects = function(){ var i=this._i, s=EL[i], o=this; var r=lbRect(i); return (r.width>0 && r.height>0) ? [r] : []; };
    try{
      Object.defineProperty(NP, "offsetWidth", {get:function(){ var i=this._i, s=EL[i], o=this; return lbRect(i).width; }, configurable:true, enumerable:true});
      Object.defineProperty(NP, "offsetHeight", {get:function(){ var i=this._i, s=EL[i], o=this; return lbRect(i).height; }, configurable:true, enumerable:true});
      Object.defineProperty(NP, "offsetTop", {get:function(){ var i=this._i, s=EL[i], o=this; var r=RECTS ? RECTS[i] : null; return r?r[1]:0; }, configurable:true, enumerable:true});
      Object.defineProperty(NP, "offsetLeft", {get:function(){ var i=this._i, s=EL[i], o=this; var r=RECTS ? RECTS[i] : null; return r?r[0]:0; }, configurable:true, enumerable:true});
      Object.defineProperty(NP, "clientWidth", {get:function(){ var i=this._i, s=EL[i], o=this; return lbRect(i).width; }, configurable:true, enumerable:true});
      Object.defineProperty(NP, "clientHeight", {get:function(){ var i=this._i, s=EL[i], o=this; return lbRect(i).height; }, configurable:true, enumerable:true});
      Object.defineProperty(NP, "scrollWidth", {get:function(){ var i=this._i, s=EL[i], o=this; return lbRect(i).width; }, configurable:true, enumerable:true});
      Object.defineProperty(NP, "scrollHeight", {get:function(){ var i=this._i, s=EL[i], o=this; return lbRect(i).height; }, configurable:true, enumerable:true});
      function lbElKids(s){ return (s.kids||[]).filter(function(k){ return EL[k] && EL[k].tag!=="#text" && EL[k].tag!=="#frag" && EL[k].tag!=="#comment"; }); }
      Object.defineProperty(NP, "childElementCount", {get:function(){ var i=this._i, s=EL[i], o=this; return lbElKids(s).length; }, configurable:true, enumerable:true});
      Object.defineProperty(NP, "firstElementChild", {get:function(){ var i=this._i, s=EL[i], o=this; var ks=lbElKids(s); return ks.length?wrap(ks[0]):null; }, configurable:true, enumerable:true});
      Object.defineProperty(NP, "lastElementChild", {get:function(){ var i=this._i, s=EL[i], o=this; var ks=lbElKids(s); return ks.length?wrap(ks[ks.length-1]):null; }, configurable:true, enumerable:true});
      Object.defineProperty(NP, "nextElementSibling", {get:function(){ var i=this._i, s=EL[i], o=this; if(s.parent<0) return null; var pk=EL[s.parent].kids, p2=pk.indexOf(i); for(var q=p2+1;q<pk.length;q++){ var tg=EL[pk[q]].tag; if(tg!=="#text"&&tg!=="#frag"&&tg!=="#comment") return wrap(pk[q]); } return null; }, configurable:true, enumerable:true});
      Object.defineProperty(NP, "previousElementSibling", {get:function(){ var i=this._i, s=EL[i], o=this; if(s.parent<0) return null; var pk=EL[s.parent].kids, p2=pk.indexOf(i); for(var q=p2-1;q>=0;q--){ var tg=EL[pk[q]].tag; if(tg!=="#text"&&tg!=="#frag"&&tg!=="#comment") return wrap(pk[q]); } return null; }, configurable:true, enumerable:true});
    }catch(e){}
    NP.prepend = function(){ var i=this._i, s=EL[i], o=this; lbSplice(i, 0, arguments); };
    NP.before = function(){ var i=this._i, s=EL[i], o=this; lbSpliceRel(i, -1, arguments); };
    NP.after = function(){ var i=this._i, s=EL[i], o=this; lbSpliceRel(i, 1, arguments); };
    NP.replaceWith = function(){ var i=this._i, s=EL[i], o=this; lbSpliceRel(i, 0, arguments); };
    NP.insertAdjacentHTML = function(pos, html){ var i=this._i, s=EL[i], o=this; lbAdjHtml(i, String(pos||"beforeend").toLowerCase(), String(html||""), null); };
    NP.insertAdjacentElement = function(pos, el){ var i=this._i, s=EL[i], o=this; if(el && el._i!==undefined){ lbAdjHtml(i, String(pos||"beforeend").toLowerCase(), "", el); return el; } return null; };
    NP.scrollIntoView = function(){ var i=this._i, s=EL[i], o=this; var r=RECTS ? RECTS[i] : null; globalThis.__LB_SCROLL__ = String(r ? r[1] : 0); };
    NP.attachShadow = function(init){ var i=this._i, s=EL[i], o=this;
      if(s._shadow >= 0) throw new Error("Failed to execute 'attachShadow': shadow root already attached");
      var ni = newNode("#shadow", ""); if(ni < 0) throw new Error("too many nodes");
      EL[ni].host = i; EL[ni]._mode = (init && init.mode) || "open"; s._shadow = ni; markDirty(); return wrap(ni);
    };
    Object.defineProperty(NP, "shadowRoot", {get:function(){ var i=this._i, s=EL[i], o=this; return (s._shadow >= 0 && EL[s._shadow]._mode === "open") ? wrap(s._shadow) : null; }, configurable:true, enumerable:true});
    NP.getRootNode = function(opt){ var i=this._i, s=EL[i], o=this;
      var p = i, g = 0;
      while(g++ < 500){ var q = EL[p]; if(q.parent >= 0) p = q.parent; else if(q.tag === "#shadow" && opt && opt.composed) p = q.host; else break; }
      return p === 0 ? globalThis.document : wrap(p);
    };
    Object.defineProperty(NP, "isConnected", {get:function(){ var i=this._i, s=EL[i], o=this; return lbConnected(i); }, configurable:true, enumerable:true});    var TXTD = {get:function(){ var i=this._i, s=EL[i], o=this; return computeText(i, 0); }, set:function(v){ var i=this._i, s=EL[i], o=this; if(s.parent >= 0) materializeChain(s.parent); s._own = String(v); s.textContent = String(v); markDirty(); }, enumerable:true, configurable:true};
    Object.defineProperty(TXT, "nodeValue", TXTD); Object.defineProperty(TXT, "data", TXTD);
    NP.nodeValue = null;
  })();
  function wrap(i){
    var s = EL[i]; if(!s) return null; if(s._w) return s._w;
    var o = Object.create(NP); o._i = i; s._w = o;
    o.nodeType = (s.tag === "#text") ? 3 : ((s.tag === "#frag" || s.tag === "#shadow") ? 11 : ((s.tag === "#comment") ? 8 : 1));
    lbSetProto(o, s);
    if(s.tag === "template") Object.defineProperty(o, "content", {get:function(){ return wrap(tplContent(i)); }, configurable:true, enumerable:true});
    if(s.tag === "#shadow"){
      Object.defineProperty(o, "host", {get:function(){ return wrap(s.host); }, configurable:true, enumerable:true});
      o.mode = s._mode; o.adoptedStyleSheets = []; o.activeElement = null;
      o.getElementById = function(id){ var r = descendants(i).filter(function(j){ return EL[j].attrs.id === String(id); }); return r.length ? wrap(r[0]) : null; };
    }
    if(s.tag === "slot"){
      o.assignedNodes = function(){ return lbAssigned(i, false); };
      o.assignedElements = function(){ return lbAssigned(i, true); };
    }
    return o;
  }
  function tplContent(i){ var s = EL[i]; if(s._content === undefined){ var cf = newNode("#frag", ""); if(cf < 0) return 0; EL[cf]._inert = true; EL[cf]._tpl = i; s._content = cf; } return s._content; }
  function lbSetProto(o, s){
    try{
      var G = globalThis, PP = (LBTAGPROTO[s.tag] && !s._up) ? LBTAGPROTO[s.tag] : s.tag === "#frag" ? (G.DocumentFragment && G.DocumentFragment.prototype) : (s.tag === "#shadow" ? (G.ShadowRoot && G.ShadowRoot.prototype) : ((s.tag === "#text" || s.tag === "#comment") ? TXT : ((G.HTMLElement && G.HTMLElement.prototype) || (G.Element && G.Element.prototype))));
      if(PP && !s._up) Object.setPrototypeOf(o, PP);
    }catch(e){}
  }
  function lbConnected(k){
    var p = k, g = 0;
    while(p >= 0 && g++ < 500){ if(p === 0) return true; var q = EL[p]; if(q.parent >= 0) p = q.parent; else if(q.tag === "#shadow") p = q.host; else return false; }
    return false;
  }
  function lbEachEl(rootI, fn){
    var st = [rootI], g = 0;
    while(st.length && g++ < 60000){
      var k = st.pop(), q = EL[k]; if(!q) continue;
      fn(k, q);
      if(q._shadow >= 0) st.push(q._shadow);
      var kk = q.kids || []; for(var z = kk.length - 1; z >= 0; z--) st.push(kk[z]);
    }
  }
  function lbAssigned(slotI, elementsOnly){
    var p = EL[slotI].parent, g = 0;
    while(p >= 0 && EL[p].tag !== "#shadow" && g++ < 500) p = EL[p].parent;
    if(p < 0) return [];
    var host = EL[p].host, nm = EL[slotI].attrs.name || "";
    return (EL[host].kids || []).filter(function(k){
      var c = EL[k]; if(c.tag === "#comment" || c.tag === "#frag") return false;
      if(c.tag === "#text") return !elementsOnly && nm === "";
      return (c.attrs.slot || "") === nm;
    }).map(wrap);
  }
  function lbAttr(i, n, ov, nv){
    var s = EL[i], d = CE.defs[s.tag], w = s._w;
    if(d && d.obs.indexOf(n) >= 0 && w && typeof w.attributeChangedCallback === "function"){
      try{ w.attributeChangedCallback(n, ov, nv); }catch(e){ globalThis.console.error("attributeChangedCallback <" + s.tag + ">: " + e); }
    }
  }
  function lbAdopt(w, k, ctor){
    var s = EL[k], pr = ctor.prototype, stop = globalThis.HTMLElement.prototype;
    while(pr && pr !== stop && pr !== Object.prototype){
      Object.getOwnPropertyNames(pr).forEach(function(n){ if(n !== "constructor" && Object.prototype.hasOwnProperty.call(w, n)){ try{ delete w[n]; }catch(e){} } });
      pr = Object.getPrototypeOf(pr);
    }
    Object.setPrototypeOf(w, ctor.prototype); s._up = true; CE.list.push(k);
  }
  function lbUpgrade(k, d){
    var s = EL[k], w = wrap(k); lbAdopt(w, k, d.ctor);
    CE.pending = w;
    try{ new d.ctor(); }catch(e){ globalThis.console.error("custom element <" + s.tag + "> constructor: " + e); }
    CE.pending = null;
    if(typeof w.attributeChangedCallback === "function") d.obs.forEach(function(a){ if(s.attrs[a] !== undefined) lbAttr(k, a, null, s.attrs[a]); });
  }
  function lbUpgradeSubtree(root){
    if(!CE.n || !EL[root] || EL[root]._inert) return;
    var todo = [];
    lbEachEl(root, function(k, q){ if(!q._up && q.tag && q.tag.charAt(0) !== "#" && q.tag.indexOf("-") > 0 && CE.defs[q.tag]) todo.push(k); });
    todo.forEach(function(k){ if(!EL[k]._up) lbUpgrade(k, CE.defs[EL[k].tag]); });
  }
  function lbCESchedule(){ if(CE.sched || !CE.n) return; CE.sched = true; Promise.resolve().then(lbCESweep); }
  function lbCESweep(){
    CE.sched = false;
    lbUpgradeSubtree(0);
    CE.list.slice().forEach(function(k){
      var q = EL[k], w = q && q._w; if(!w) return;
      var c = lbConnected(k);
      if(c && !q._conn){ q._conn = true; if(typeof w.connectedCallback === "function"){ try{ w.connectedCallback(); }catch(e){ globalThis.console.error("connectedCallback <" + q.tag + ">: " + e); } } }
      else if(!c && q._conn){ q._conn = false; if(typeof w.disconnectedCallback === "function"){ try{ w.disconnectedCallback(); }catch(e){ globalThis.console.error("disconnectedCallback <" + q.tag + ">: " + e); } } }
    });
  }
  function lbTreeWalker(root, what){
    what = (what === undefined) ? 0xFFFFFFFF : (what >>> 0);
    var rootI = (root && root._i !== undefined) ? root._i : 0;
    var tw = {root:root, whatToShow:what, currentNode:root, filter:null};
    function ok(k){ var t = EL[k].tag, bit = t === "#text" ? 4 : (t === "#comment" ? 128 : ((t === "#frag" || t === "#shadow") ? 1024 : 1)); return (what & bit) !== 0; }
    function nextPre(k){
      var q = EL[k]; if(q.kids && q.kids.length) return q.kids[0];
      while(k >= 0 && k !== rootI){ var p = EL[k].parent; if(p < 0) return -1; var sib = EL[p].kids, at = sib.indexOf(k); if(at >= 0 && at + 1 < sib.length) return sib[at + 1]; k = p; }
      return -1;
    }
    tw.nextNode = function(){
      var k = (tw.currentNode && tw.currentNode._i !== undefined) ? tw.currentNode._i : rootI, g = 0;
      while(g++ < 60000){ k = nextPre(k); if(k < 0) return null; if(ok(k)){ tw.currentNode = wrap(k); return tw.currentNode; } }
      return null;
    };
    tw.parentNode = function(){ var k = tw.currentNode && tw.currentNode._i; if(k === undefined || k === rootI) return null; var p = EL[k].parent; if(p < 0) return null; tw.currentNode = wrap(p); return tw.currentNode; };
    return tw;
  }
  function matchSimple(si, part){ var s=EL[si]; if(!s) return false;
    if(!part) return false;
    var i=0, tag="";
    if(part[0]==="*"){ tag="*"; i=1; } else { while(i<part.length && /[A-Za-z0-9_-]/.test(part[i])) i++; tag=part.slice(0,i); }
    if(tag && tag!=="*" && s.tag.toLowerCase()!==tag.toLowerCase()) return false;
    while(i<part.length){
      var c=part[i];
      if(c==="#"||c==="."){
        var j=i+1; while(j<part.length && /[A-Za-z0-9_-]/.test(part[j])) j++;
        var v=part.slice(i+1,j); if(!v) return false;
        if(c==="#"){ if(s.attrs.id!==v) return false; }
        else if((" "+(s.className||"")+" ").indexOf(" "+v+" ")<0) return false;
        i=j;
      } else if(c==="["){
        var e=part.indexOf("]",i); if(e<0) return false;
        var inner=part.slice(i+1,e), m=inner.match(/^([A-Za-z0-9_-]+)\s*(?:([~|^$*]?=)\s*(.*))?$/);
        if(!m) return false;
        var av=s.attrs[m[1].toLowerCase()];
        if(m[2]){
          if(av===undefined) return false;
          var want=m[3].trim().replace(/^["']|["']$/g,"");
          if(m[2]==="=" && av!==want) return false;
          if(m[2]==="^=" && av.indexOf(want)!==0) return false;
          if(m[2]==="$=" && av.substr(av.length-want.length)!==want) return false;
          if(m[2]==="*=" && av.indexOf(want)<0) return false;
          if(m[2]==="~=" && (" "+av+" ").indexOf(" "+want+" ")<0) return false;
          if(m[2]==="|=" && !(av===want||av.indexOf(want+"-")===0)) return false;
        } else if(av===undefined) return false;
        i=e+1;
      } else if(c===":"){
        var dbl = part[i+1]===":"; if(dbl) i++;
        var j=i+1; while(j<part.length && /[A-Za-z-]/.test(part[j])) j++;
        var pn=part.slice(i+1,j).toLowerCase(), parg=null;
        if(part[j]==="("){ var dep=0, k=j; for(;k<part.length;k++){ if(part[k]==="(") dep++; else if(part[k]===")"){ dep--; if(!dep) break; } } parg=part.slice(j+1,k); j=k+1; }
        if(dbl){ /* pseudo-element: match the element itself */ }
        else if(pn==="root"){ if(s.parent>=0) return false; }
        else if(pn==="empty"){ if(computeText(si,0).replace(/\s+/g,"")!=="") return false; }
        else if(pn==="checked"){ if(s.attrs.checked===undefined) return false; }
        else if(pn==="disabled"){ if(s.attrs.disabled===undefined) return false; }
        else if(pn==="enabled"){ if(s.attrs.disabled!==undefined) return false; }
        else if(pn==="required"){ if(s.attrs.required===undefined) return false; }
        else if(pn==="link"){ if(s.tag.toLowerCase()!=="a" || s.attrs.href===undefined) return false; }
        else if(pn==="visited"||pn==="hover"||pn==="focus"||pn==="active"||pn==="target"){ return false; }
        else if(pn==="not"){ if(parg && matchSimple(si, parg.trim())) return false; }
        else if(pn==="is"||pn==="where"){ var okL=false; if(parg){ parg.split(",").forEach(function(x){ if(matchSimple(si,x.trim())) okL=true; }); } if(!okL) return false; }
        else if(pn==="has"){ var foundH=false; if(parg){ var inner=parg.trim().split(/\s+/).pop(); descendants(si).forEach(function(dj){ if(!foundH && matchSimple(dj, inner)) foundH=true; }); } if(!foundH) return false; }
        else if(pn==="first-child"||pn==="last-child"||pn==="only-child"||pn==="first-of-type"||pn==="last-of-type"||pn==="only-of-type"||pn==="nth-child"||pn==="nth-of-type"||pn==="nth-last-child"){
          var pc = s.parent>=0 ? (EL[s.parent].kids||[]).filter(function(x){ return EL[x] && EL[x].tag!=="#text" && EL[x].tag!=="#frag" && EL[x].tag!=="#comment"; }) : [si];
          if(pn.indexOf("of-type")>=0) pc=pc.filter(function(x){ return EL[x].tag===s.tag; });
          var pos=pc.indexOf(si)+1; if(pn==="nth-last-child") pos=pc.length-pos+1;
          if(pn==="first-child"||pn==="first-of-type"){ if(pos!==1) return false; }
          else if(pn==="last-child"||pn==="last-of-type"){ if(pos!==pc.length) return false; }
          else if(pn==="only-child"||pn==="only-of-type"){ if(pc.length!==1) return false; }
          else { var ex=(parg||"").replace(/\s+/g,"").toLowerCase(), hit=false;
            if(ex==="odd") hit=pos%2===1; else if(ex==="even") hit=pos%2===0;
            else if(/^-?\d+$/.test(ex)) hit=pos===parseInt(ex,10);
            else { var mm=ex.match(/^(-?\d*)n([+-]\d+)?$/); if(mm){ var a=(mm[1]===""||mm[1]==="-") ? (mm[1]==="-"?-1:1) : parseInt(mm[1],10); var b=mm[2]?parseInt(mm[2],10):0; if(a===0) hit=pos===b; else { var dd=pos-b; hit=(dd%a===0 && dd/a>=0); } } }
            if(!hit) return false; }
        }
        /* :valid/:invalid and unknown pseudos: approximate as matching */
        i=j;
      } else return false;
    }
    return true;
  }
  function matchChain(si, steps){
    function step(idx, pos){
      if(idx<0 || !EL[idx] || !matchSimple(idx, steps[pos].s)) return false;
      if(pos===0) return true;
      var comb=steps[pos].c, np=EL[idx].parent;
      if(comb===">"){ return np>=0 && step(np,pos-1); }
      if(comb==="+"){ if(np<0) return false; var pk=EL[np].kids, at=pk.indexOf(idx); for(var q=at-1;q>=0;q--){ var t=EL[pk[q]].tag; if(t!=="#text"&&t!=="#frag"&&t!=="#comment") return step(pk[q],pos-1); } return false; }
      if(comb==="~"){ if(np<0) return false; var pk2=EL[np].kids, at2=pk2.indexOf(idx); for(var q2=at2-1;q2>=0;q2--){ var t2=EL[pk2[q2]].tag; if(t2!=="#text"&&t2!=="#frag"&&t2!=="#comment"&&step(pk2[q2],pos-1)) return true; } return false; }
      var anc=np, guard=0; while(anc>=0 && guard++<300){ if(step(anc,pos-1)) return true; anc=EL[anc].parent; } return false;
    }
    return step(si, steps.length-1);
  }
  function lbParseGroup(g){
    var steps=[], buf="", comb="", depth=0, brk=0, i=0;
    function flush(){ var t=buf.trim(); if(t){ steps.push({c: steps.length ? (comb||" ") : "", s:t}); } buf=""; comb=""; }
    while(i<g.length){
      var ch=g[i];
      if(depth===0 && brk===0 && (ch===">"||ch==="+"||ch==="~")){ flush(); comb=ch; i++; while(i<g.length && /\s/.test(g[i])) i++; continue; }
      if(depth===0 && brk===0 && /\s/.test(ch)){ flush(); if(steps.length) comb=" "; i++; while(i<g.length && /\s/.test(g[i])) i++; continue; }
      if(ch==="(") depth++; else if(ch===")") depth--; else if(ch==="[") brk++; else if(ch==="]") brk--;
      buf+=ch; i++;
    }
    flush(); return steps;
  }
  function lbSplitGroups(sel){
    var out=[], buf="", depth=0, brk=0;
    for(var i=0;i<sel.length;i++){ var ch=sel[i]; if(ch==="(")depth++; else if(ch===")")depth--; else if(ch==="[")brk++; else if(ch==="]")brk--;
      if(ch===","&&depth===0&&brk===0){ out.push(buf); buf=""; } else buf+=ch; }
    if(buf.trim()) out.push(buf); return out;
  }
  function queryAll(sel, within){
    var cand = (within===undefined||within<0) ? lbLightTree() : descendants(within);   // document-level queries see the light DOM only: not shadow trees, template content or detached nodes
    var groups = lbSplitGroups(String(sel)).map(lbParseGroup).filter(function(g){ return g.length; });
    var out=[];
    cand.forEach(function(j){ if(EL[j].tag && groups.some(function(g){ return matchChain(j,g); })) out.push(wrap(j)); });
    return out;
  }
  function byTag(t){
    var out=[];
    lbLightTree().forEach(function(j){ var s=EL[j]; if(!t||t==="*"||s.tag.toLowerCase()===String(t).toLowerCase()) out.push(wrap(j)); });
    return out;
  }
  var bodyI=-1; EL.forEach(function(s,j){ if(bodyI<0 && s.tag.toLowerCase()==="body") bodyI=j; });
  var headI=-1; EL.forEach(function(s,j){ if(headI<0 && s.tag.toLowerCase()==="head") headI=j; });
  globalThis.document = {
    title: globalThis.__LB_TITLE__ || "",
    documentElement: wrap(0),
    body: bodyI>=0 ? wrap(bodyI) : null,
    head: headI>=0 ? wrap(headI) : null,
    getElementById:function(id){ var lt = lbLightTree(); for(var q=0;q<lt.length;q++) if(EL[lt[q]].attrs.id===String(id)) return wrap(lt[q]); return null; },
    getElementsByTagName: byTag,
    getElementsByClassName:function(c){ return queryAll("."+String(c).split(/\s+/)[0]); },
    querySelector:function(sel){ var r=queryAll(sel); return r.length?r[0]:null; },
    querySelectorAll:function(sel){ return queryAll(sel); },
    createElement:function(t){ var tag = String(t).toLowerCase(); if(!/^[a-z][a-z0-9-]*$/.test(tag)) tag = "div"; var ni = newNode(tag, ""); if(ni < 0) return null; var w = wrap(ni); if(tag === "template") tplContent(ni); if(CE.n) lbUpgradeSubtree(ni); return w; },
    createElementNS:function(ns, t){ return globalThis.document.createElement(String(t).replace(/^.*:/, "")); },
    createTreeWalker:function(r, w){ return lbTreeWalker(r, w); },
    dispatchEvent:function(ev){ if(!ev || !ev.type) return false; if(!ev.target) ev.target = globalThis.document; return lbFire(-1, ev, ev.bubbles === true); },
    importNode:function(n, deep){ return n.cloneNode(!!deep); },
    adoptNode:function(n){ return n; },
    currentScript:null,
    createTextNode:function(t){ var ni = newNode("#text", String(t)); return ni >= 0 ? wrap(ni) : null; },
    createDocumentFragment:function(){ var ni = newNode("#frag", ""); return ni >= 0 ? wrap(ni) : null; },
    addEventListener:function(t,f){ (listeners.document[t]=listeners.document[t]||[]).push(f); },
    removeEventListener:function(t,f){ var a=listeners.document[t]||[]; var i=a.indexOf(f); if(i>=0) a.splice(i,1); }
  };
  try { var __lb_t = globalThis.document.title || ""; Object.defineProperty(globalThis.document, "title", {get:function(){ return globalThis.__LB_TIT__ || ""; }, set:function(v){ globalThis.__LB_TIT__ = String(v); globalThis.__LB_DIRTY__ = 1; }, enumerable:true, configurable:true}); globalThis.__LB_TIT__ = __lb_t; } catch(e){}
  if(typeof globalThis.URL !== "function"){
    function lbUrlParseAbs(s){
      var m=String(s).match(/^([A-Za-z][A-Za-z0-9+.-]*):\/\/([^\/\?#]*)([^?#]*)(\?[^#]*)?(#[\s\S]*)?$/);
      if(!m) return null;
      var auth=m[2], hostname=auth, port="";
      if(auth.charAt(0)==="["){ var cbi=auth.indexOf("]"); if(cbi>=0){ hostname=auth.slice(0,cbi+1); if(auth.charAt(cbi+1)===":") port=auth.slice(cbi+2); } }
      else { var ci=auth.lastIndexOf(":"); if(ci>=0){ hostname=auth.slice(0,ci); port=auth.slice(ci+1); } }
      var protocol=m[1].toLowerCase()+":", host=hostname+(port?":"+port:"");
      var pathname=m[3]||"/", search=m[4]||"", hash=m[5]||"";
      return {protocol:protocol, host:host, hostname:hostname, port:port, pathname:pathname, search:search, hash:hash, origin:protocol+"//"+host, href:protocol+"//"+host+pathname+search+hash};
    }
    function lbUrlResolve(u, base){
      u=String(u==null?"":u);
      if(/^[A-Za-z][A-Za-z0-9+.-]*:\/\//.test(u)) return u;
      var bp=base ? lbUrlParseAbs(String(base)) : null;
      if(!bp) return u;
      if(u==="") return bp.href;
      if(u.indexOf("//")===0) return bp.protocol+u;
      if(u.charAt(0)==="#") return bp.origin+bp.pathname+bp.search+u;
      if(u.charAt(0)==="?") return bp.origin+bp.pathname+u;
      var hashPart="", queryPart="";
      var hi=u.indexOf("#"); if(hi>=0){ hashPart=u.slice(hi); u=u.slice(0,hi); }
      var qi=u.indexOf("?"); if(qi>=0){ queryPart=u.slice(qi); u=u.slice(0,qi); }
      if(u.charAt(0)==="/") return bp.origin+u+queryPart+hashPart;
      var dir=bp.pathname.slice(0,bp.pathname.lastIndexOf("/")+1);
      var parts=(dir+u).split("/"), out=[];
      for(var pi=0;pi<parts.length;pi++){ var sg=parts[pi]; if(sg===".."){ if(out.length>1) out.pop(); } else if(sg!==".") out.push(sg); }
      var lastSg=parts[parts.length-1]; if(lastSg==="." || lastSg==="..") out.push("");   // a trailing dot segment means "the directory"
      var joined=out.join("/"); if(joined.charAt(0)!=="/") joined="/"+joined;
      return bp.origin+joined+queryPart+hashPart;
    }
    function LBURLSP(init){
      this._p=[]; var self=this;
      function add(k,v){ self._p.push([String(k),String(v)]); }
      if(typeof init==="string"){ var s2=init.charAt(0)==="?"?init.slice(1):init; s2.split("&").forEach(function(qp){ if(!qp) return; var e=qp.indexOf("="); var k=e>=0?qp.slice(0,e):qp, v=e>=0?qp.slice(e+1):""; try{ add(decodeURIComponent(k.replace(/\+/g," ")), decodeURIComponent(v.replace(/\+/g," "))); }catch(x){ add(k,v); } }); }
      else if(Array.isArray(init)){ init.forEach(function(qp){ if(qp && qp.length>=2) add(qp[0],qp[1]); }); }
      else if(init && typeof init==="object"){ for(var kk in init) if(Object.prototype.hasOwnProperty.call(init,kk)) add(kk,init[kk]); }
    }
    LBURLSP.prototype.get=function(k){ k=String(k); for(var i=0;i<this._p.length;i++) if(this._p[i][0]===k) return this._p[i][1]; return null; };
    LBURLSP.prototype.getAll=function(k){ var o=[], kk=String(k); this._p.forEach(function(qp){ if(qp[0]===kk) o.push(qp[1]); }); return o; };
    LBURLSP.prototype.has=function(k){ return this.get(k)!==null; };
    LBURLSP.prototype.set=function(k,v){ var f=false, kk=String(k); this._p=this._p.filter(function(qp){ if(qp[0]===kk){ if(!f){ qp[1]=String(v); f=true; return true; } return false; } return true; }); if(!f) this._p.push([kk,String(v)]); };
    LBURLSP.prototype.append=function(k,v){ this._p.push([String(k),String(v)]); };
    LBURLSP.prototype.delete=function(k){ var kk=String(k); this._p=this._p.filter(function(qp){ return qp[0]!==kk; }); };
    LBURLSP.prototype.forEach=function(cb){ var self=this; this._p.forEach(function(qp){ cb(qp[1],qp[0],self); }); };
    LBURLSP.prototype.toString=function(){ return this._p.map(function(qp){ return encodeURIComponent(qp[0])+"="+encodeURIComponent(qp[1]); }).join("&"); };
    globalThis.URLSearchParams=LBURLSP;
    globalThis.URL=function(uin, base){
      var pr=lbUrlParseAbs(lbUrlResolve(uin, base));
      if(!pr) throw new Error("Invalid URL: "+uin);
      this.protocol=pr.protocol; this.host=pr.host; this.hostname=pr.hostname; this.port=pr.port;
      this.pathname=pr.pathname; this.search=pr.search; this.hash=pr.hash; this.origin=pr.origin; this.href=pr.href;
      this.searchParams=new LBURLSP(pr.search);
    };
    globalThis.URL.prototype.toString=function(){ return this.href; };
    globalThis.URL.prototype.toJSON=function(){ return this.href; };
    globalThis.URL.createObjectURL=function(){ return "blob:litebrowser-stub"; };
    globalThis.URL.revokeObjectURL=function(){};
    globalThis.URL.canParse=function(uin){ try{ return !!lbUrlParseAbs(lbUrlResolve(uin,"")); }catch(e){ return false; } };
  }
  var href = globalThis.__LB_URL__ || "";
  function nav(u){ globalThis.__LB_NAV__ = String(u); }
  var loc = {protocol:"", host:"", hostname:"", pathname:"", search:"", hash:"", origin:"", assign:nav, replace:nav, reload:function(){}, toString:function(){ return href; }};
  try { var u=new URL(href); loc.protocol=u.protocol; loc.host=u.host; loc.hostname=u.hostname; loc.pathname=u.pathname; loc.search=u.search; loc.hash=u.hash; loc.origin=u.origin; } catch(e){}
  Object.defineProperty(loc,"href",{get:function(){ return href; }, set:function(v){ href=String(v); nav(v); }, enumerable:true, configurable:true});
  globalThis.location = loc;
  globalThis.window = globalThis; globalThis.self = globalThis;
  globalThis.navigator = {userAgent:globalThis.__LB_UA__||"", appVersion:String(globalThis.__LB_UA__||"").replace(/^Mozilla\//,""), platform:"Linux aarch64", language:"en-US", languages:["en-US","en"], onLine:true, cookieEnabled:true, hardwareConcurrency:4, maxTouchPoints:0, vendor:"", doNotTrack:null, pdfViewerEnabled:false, webdriver:false};
  globalThis.innerWidth = globalThis.__LB_W__ || 0;
  globalThis.innerHeight = globalThis.__LB_H__ || 0;
  globalThis.setTimeout = function(cb,ms){ return globalThis.__lb_set_timeout(cb,ms); };
  globalThis.setInterval = function(cb,ms){ return globalThis.__lb_set_interval(cb,ms); };
  globalThis.clearTimeout = function(id){ return globalThis.__lb_clear_timer(id); };
  globalThis.clearInterval = globalThis.clearTimeout;
  globalThis.alert = function(m){ globalThis.console.log("alert: "+m); };
  function lbStore(area){
    var m = {};
    try {
      var raw = globalThis.__lb_storage_get ? (globalThis.__lb_storage_get(area, href||"")||"") : "";
      raw.split("\n").forEach(function(l){ if(!l) return; var pp=l.split("\t"); if(pp.length>1){ try{ m[decodeURIComponent(pp[0])]=decodeURIComponent(pp.slice(1).join("\t")); }catch(e){ m[pp[0]]=pp.slice(1).join("\t"); } } });
    } catch(e){}
    function put(){ try{ var lines=[]; for(var k in m) lines.push(encodeURIComponent(k)+"\t"+encodeURIComponent(m[k])); if(globalThis.__lb_storage_set) globalThis.__lb_storage_set(area, href||"", lines.join("\n")); }catch(e){} }
    return { getItem:function(k){ k=String(k); return k in m ? m[k] : null; },
      setItem:function(k,v){ m[String(k)]=String(v); put(); },
      removeItem:function(k){ delete m[String(k)]; put(); },
      clear:function(){ m={}; put(); },
      key:function(i){ var ks=Object.keys(m); return i<ks.length?ks[i]:null; },
      get length(){ return Object.keys(m).length; } };
  }
  globalThis.localStorage = lbStore("local");
  globalThis.sessionStorage = lbStore("session");
  globalThis.addEventListener = function(t,f){ (listeners.window[t]=listeners.window[t]||[]).push(f); };
  globalThis.removeEventListener = function(t,f){ var a=listeners.window[t]||[]; var i=a.indexOf(f); if(i>=0) a.splice(i,1); };
  /* ---- Phase 51: geometry / generic events / observers / environment ---- */
  var RECTS = {}, SCROLLY = 0, VPH = 0;
  function lbRect(i){
    var r = RECTS ? RECTS[i] : null;
    var x = r ? r[0] : 0, y = r ? r[1] : 0, w = r ? r[2] : 0, h = r ? r[3] : 0;
    var sy = SCROLLY || 0, vy = y - sy;
    return {x:x, y:vy, left:x, top:vy, right:x+w, bottom:vy+h, width:w, height:h,
            toJSON:function(){ return {x:x, y:vy, width:w, height:h}; }};
  }
  globalThis.lbErrText = lbErrText;
  function lbErrText(e){ var t = String(e); try{ if(e && e.stack) t += " | " + String(e.stack).split("\n").slice(0, 3).join(" | "); }catch(x){} return t; }
  function lbFire(idx, ev, bubbles){
    if(!ev || !ev.type) return false;
    if(!ev.target) ev.target = idx>=0 ? wrap(idx) : globalThis.document;
    if(ev.defaultPrevented===undefined) ev.defaultPrevented=false;
    if(typeof ev.preventDefault!=="function") ev.preventDefault=function(){ ev.defaultPrevented=true; };
    if(typeof ev.composedPath!=="function") ev.composedPath=function(){
      var path = [], p = idx, g = 0;
      while(p >= 0 && g++ < 500){ path.push(wrap(p)); var q = EL[p]; p = q.parent >= 0 ? q.parent : (q.tag === "#shadow" ? q.host : -1); }
      if(idx >= 0) path.push(globalThis.document);
      path.push(globalThis); return path;
    };
    if(ev.composed===undefined) ev.composed=true;
    if(ev.timeStamp===undefined) ev.timeStamp=Date.now();
    if(ev.srcElement===undefined) ev.srcElement=ev.target;
    if(ev.eventPhase===undefined) ev.eventPhase=2;
    if(typeof ev.stopPropagation!=="function") ev.stopPropagation=function(){ ev._lbStop=true; };
    if(typeof ev.stopImmediatePropagation!=="function") ev.stopImmediatePropagation=function(){ ev._lbStop=true; ev._lbStopI=true; };
    var p=idx, guard=0;
    while(p>=0 && guard++<300){
      var s=EL[p], o=wrap(p); ev.currentTarget=o;
      var ls=((s._ls && s._ls[ev.type]) || []).slice();
      for(var li=0; li<ls.length; li++){ try{ var lf=ls[li]; if(typeof lf==="function") lf.call(o,ev); else lf.handleEvent(ev); }catch(e){ globalThis.console.error(lbErrText(e)); } if(ev._lbStopI) break; }
      if(!ev._lbStopI && s.attrs && s.attrs["on"+ev.type]!==undefined){ try{ new Function("event", s.attrs["on"+ev.type]).call(o,ev); }catch(e){ globalThis.console.error(lbErrText(e)); } }
      if(ev._lbStop || ev._lbStopI || !bubbles) break;
      p = s.parent >= 0 ? s.parent : ((s.tag === "#shadow" && ev.composed !== false) ? s.host : -1);
    }
    if(!ev._lbStop && !ev._lbStopI){
      var dl=(listeners.document[ev.type]||[]).slice();
      for(var di=0; di<dl.length && !ev._lbWin; di++){ ev.currentTarget=globalThis.document; try{ if(typeof dl[di]==="function") dl[di].call(globalThis.document,ev); else dl[di].handleEvent(ev); }catch(e){ globalThis.console.error(lbErrText(e)); } }
      var wl=(listeners.window[ev.type]||[]).slice();
      for(var wi=0; wi<wl.length; wi++){ ev.currentTarget=globalThis; try{ if(typeof wl[wi]==="function") wl[wi].call(globalThis,ev); else wl[wi].handleEvent(ev); }catch(e){ globalThis.console.error(lbErrText(e)); } }
      if(idx<0){ var wp=globalThis["on"+ev.type]; if(typeof wp==="function"){ try{ wp.call(globalThis,ev); }catch(e){ globalThis.console.error(lbErrText(e)); } } }
    }
    ev.currentTarget=null;
    return !ev.defaultPrevented;
  }
  globalThis.__lb_event = function(idx, type, key){
    if(idx===undefined||idx===null||idx<0||idx>=EL.length) return {handled:false, prevented:false};
    var ev={type:String(type), target:wrap(idx), currentTarget:null, bubbles:true, cancelable:true, defaultPrevented:false, _lbStop:false, _lbStopI:false,
      preventDefault:function(){ ev.defaultPrevented=true; }, stopPropagation:function(){ ev._lbStop=true; },
      stopImmediatePropagation:function(){ ev._lbStop=true; ev._lbStopI=true; },
      clientX:0, clientY:0, pageX:0, pageY:0, screenX:0, screenY:0, button:0, buttons:0,
      key:"", code:"", keyCode:0, which:0, altKey:false, ctrlKey:false, shiftKey:false, metaKey:false, detail:0, relatedTarget:null};
    if(key){   // keyboard events: what pages with their own search/chat boxes (no <form>) listen for
      var KC = {Enter:13, Backspace:8, Tab:9, Escape:27, " ":32, ArrowLeft:37, ArrowUp:38, ArrowRight:39, ArrowDown:40, Delete:46};
      ev.key = String(key); ev.code = key.length === 1 ? (/[a-z]/i.test(key) ? "Key" + key.toUpperCase() : (/\d/.test(key) ? "Digit" + key : "")) : (key === " " ? "Space" : String(key));
      ev.keyCode = ev.which = KC[key] || key.charCodeAt(0); ev.composed = true; ev.isTrusted = true; ev.repeat = false;
    }
    lbFire(idx, ev, true);
    return {handled:true, prevented:ev.defaultPrevented};
  };
  globalThis.__lb_setfield = function(i, v, chk, selv){
    var s=EL[i]; if(!s) return;
    if(s.tag==="textarea"){ materializeChain(i); s._own=String(v); s.kids=[]; s.textContent=String(v); return; }
    if(s.tag==="select"){
      descendants(i).forEach(function(dj){ var ds=EL[dj]; if(ds.tag==="option"){ var ov = ds.attrs.value!==undefined ? ds.attrs.value : computeText(dj,0); if(ov===String(selv)) ds.attrs.selected="selected"; else delete ds.attrs.selected; } });
      return;
    }
    if(s.tag==="input" && (s.attrs.type==="checkbox"||s.attrs.type==="radio")){ if(chk) s.attrs.checked="checked"; else delete s.attrs.checked; }
    else s.attrs.value=String(v);
  };
  globalThis.__lb_formof = function(idx){ var p=EL[idx]?EL[idx].parent:-1, g2=0; while(p>=0 && g2++<300){ if(EL[p].tag==="form") return p; p=EL[p].parent; } return -1; };
  function lbFragFromArgs(args){
    var fi=newNode("#frag",""); if(fi<0) return -1;
    for(var a=0;a<args.length;a++){ var x=args[a];
      if(typeof x==="string"){ var ti=newNode("#text",x); if(ti>=0) addKid(fi,ti); }
      else if(x && x._i!==undefined){ detach(x._i); addKid(fi,x._i); }
    }
    return fi;
  }
  function lbMoveKids(fi, parentI, at){
    var nk=EL[fi].kids.slice(); EL[fi].kids=[];
    materializeChain(parentI);
    nk.forEach(function(k){ EL[k].parent=parentI; });
    if(at<0 || at>EL[parentI].kids.length) at=EL[parentI].kids.length;
    EL[parentI].kids.splice.apply(EL[parentI].kids, [at,0].concat(nk));
  }
  function lbSplice(i, at, args){ var fi=lbFragFromArgs(args); if(fi>=0){ lbMoveKids(fi,i,at); markDirty(); } }
  function lbSpliceRel(i, where, args){
    var s=EL[i]; if(s.parent<0) return;
    var p=s.parent;
    var fi=lbFragFromArgs(args); if(fi<0) return;
    if(where===0){ var at=EL[p].kids.indexOf(i); detach(i); lbMoveKids(fi,p,at); }
    else { var at2=EL[p].kids.indexOf(i); lbMoveKids(fi,p, where<0?at2:at2+1); }
    markDirty();
  }
  function lbAdjHtml(i, pos, html, elNode){
    var s=EL[i];
    function getFrag(){
      if(elNode && elNode._i!==undefined){ var f1=newNode("#frag",""); if(f1>=0){ detach(elNode._i); addKid(f1,elNode._i); } return f1; }
      var f2=newNode("#frag",""); if(f2>=0) parseInto(f2, html||""); return f2;
    }
    if(pos==="beforeend"){ var f=getFrag(); if(f>=0) lbMoveKids(f,i,-1); markDirty(); return; }
    if(pos==="afterbegin"){ var f3=getFrag(); if(f3>=0) lbMoveKids(f3,i,0); markDirty(); return; }
    if(s.parent<0) return;
    var p=s.parent, at2=EL[p].kids.indexOf(i);
    var f4=getFrag(); if(f4<0) return;
    lbMoveKids(f4,p, pos==="beforebegin"?at2:at2+1); markDirty();
  }
  var lbIOs = [];
  // After the first layout of a scripted page: which of the interesting elements ended up with no box, and what hides them?
  function lbBoxDiag(){
    var log = function(m){ globalThis.console.log("boxes: " + m); };
    var want = [["tag","ia-topnav"],["tag","ia-topnav-primary-nav"],["tag","ia-dropdown-search-bar"],["id","search-input"],["id","search-button"],["tag","main"],["tag","router-slot"],["tag","home-page"],["id","wayback-search-container"],["tag","ia-wayback-search-form"],["tag","home-page-hero-block"]];
    var found = {};
    lbEachEl(0, function(k, q){ want.forEach(function(w){ var key = w[0] + ":" + w[1]; if(found[key] !== undefined) return; if((w[0] === "tag" && q.tag === w[1]) || (w[0] === "id" && q.attrs && q.attrs.id === w[1])) found[key] = k; }); });
    var css = LBEMITCSS.join("\n"), rules = [], m, re = /([^{}]+)\{([^{}]*)\}/g;
    while((m = re.exec(css)) !== null && rules.length < 6000) rules.push([m[1].trim(), m[2]]);
    function nm(k){ var q = EL[k]; return q.tag + (q.attrs && q.attrs.id ? "#" + q.attrs.id : "") + (q.attrs && q.attrs["class"] ? "." + String(q.attrs["class"]).trim().split(/\s+/).join(".") : "") + (q.attrs && q.attrs.hidden !== undefined ? "[hidden]" : ""); }
    function hiders(k){
      var q = EL[k], toks = [q.tag]; if(q.attrs && q.attrs.id) toks.push("#" + q.attrs.id); if(q.attrs && q.attrs["class"]) String(q.attrs["class"]).trim().split(/\s+/).forEach(function(c){ if(c) toks.push("." + c); });
      var out = [];
      rules.forEach(function(r){ if(out.length >= 4) return; if(!/display\s*:\s*none|visibility\s*:\s*hidden|opacity\s*:\s*0(?!\.)|(^|;)\s*(max-)?height\s*:\s*0(px)?\s*(;|$)/.test(r[1])) return;
        var hit = toks.some(function(t){ var esc = t.replace(/[.#]/g, "\\$&"); return new RegExp("(^|[^\\w-])" + esc + "($|[^\\w-])").test(r[0]); });
        if(hit) out.push(r[0].slice(0, 90) + "{" + r[1].replace(/\s+/g, " ").slice(0, 90) + "}"); });
      return out;
    }
    log("layout has " + Object.keys(RECTS).length + " boxes for " + EL.length + " nodes (viewport " + VPH + ")");
    want.forEach(function(w){
      var k = found[w[0] + ":" + w[1]];
      if(k === undefined){ log(w[1] + ": not in the DOM"); return; }
      var r = RECTS[k]; if(r){ log(nm(k) + ": box x=" + r[0] + " y=" + r[1] + " w=" + r[2] + " h=" + r[3]); return; }
      var chain = [], idxs = [], p = k, g = 0;
      while(g++ < 80){ var q = EL[p]; if(q.tag !== "#shadow" && q.tag !== "#frag"){ chain.push(nm(p)); idxs.push(p); if(RECTS[p]) break; } var par = q.parent >= 0 ? q.parent : (q.tag === "#shadow" ? q.host : -1); if(par < 0) break; p = par; }
      log(nm(k) + ": NO BOX. Boxless chain (child to parent): " + chain.slice(0, 8).join(" < "));
      var seen = {}, shown = 0;
      idxs.slice(0, 8).forEach(function(kk){ hiders(kk).forEach(function(h){ if(!seen[h] && shown < 8){ seen[h] = 1; shown++; log("  rule that may hide " + nm(kk) + ": " + h); } }); });
    });
  }
  function lbRootMargin(io, which){   // vertical rootMargin in px ("200px", "10px 0px", ...); percentages use the viewport height
    var rm = String((io._opts && io._opts.rootMargin) || "0px").trim().split(/\s+/), v = rm[which === 0 ? 0 : (rm.length > 2 ? 2 : 0)] || "0px";
    var n = parseFloat(v) || 0; return /%$/.test(v) ? n * (VPH || 0) / 100 : n;
  }
  function lbIOCheck(force){
    if(globalThis.__lb_iodebug) globalThis.console.log("IOCHECK rectVer=" + RECTMUT + " rendered=" + SERMUT + " dom=" + MUT + " scrollY=" + SCROLLY + " vph=" + VPH);
    if(RECTMUT !== MUT){ var nowT = Date.now(); if(!globalThis.__lb_iohold || nowT - globalThis.__lb_iohold > 4000){ globalThis.__lb_iohold = nowT; globalThis.console.log("observers: holding notifications, layout is from DOM version " + RECTMUT + " (rendered " + SERMUT + "), DOM is at " + MUT); } return; }   // the layout is older than the DOM: reporting would use stale geometry; the next re-render pushes fresh rectangles and re-checks
    lbIOs.forEach(function(io){
      var entries=[];
      Object.keys(io._obs).forEach(function(k){
        var idx=+k, inter=false, ratio=0, r=RECTS ? RECTS[idx] : null;
        if(r && VPH){
          var top=r[1]-(SCROLLY||0), h=r[3], mt=lbRootMargin(io, 0), mb=lbRootMargin(io, 2);
          var visTop=Math.max(top,-mt), visBot=Math.min(top+h, VPH+mb);
          ratio = h>0 ? Math.max(0,visBot-visTop)/h : 0;
          inter = (top+h > -mt) && (top < VPH + mb);
        } else inter=false;   // no layout yet, or the element has no box: not visible (assuming "visible" made infinite-scroll pages load forever)
        if(io._obs[k]===null || inter!==io._obs[k]){   // first look always reports (spec), afterwards only on change
          io._obs[k]=inter;
          entries.push({target:wrap(idx), isIntersecting:inter, intersectionRatio:ratio,
                        time:(globalThis.performance && globalThis.performance.now) ? globalThis.performance.now() : 0,
                        boundingClientRect:lbRect(idx), intersectionRect:lbRect(idx), rootBounds:null});
        }
      });
      if(entries.length){ try{ io._cb(entries, io); }catch(e){ globalThis.console.error(lbErrText(e)); } }
    });
  }
  globalThis.IntersectionObserver = function(cb, opts){ this._cb = typeof cb==="function" ? cb : function(){}; this._obs={}; this._opts=opts||{}; lbIOs.push(this); };
  globalThis.IntersectionObserver.prototype.observe = function(el){ if(!el || el._i===undefined) return; if(this._obs[el._i]===undefined) this._obs[el._i]=null; setTimeout(function(){ lbIOCheck(false); },0); };
  globalThis.IntersectionObserver.prototype.unobserve = function(el){ if(el && el._i!==undefined) delete this._obs[el._i]; };
  globalThis.IntersectionObserver.prototype.disconnect = function(){ this._obs={}; };
  globalThis.IntersectionObserver.prototype.takeRecords = function(){ return []; };
  globalThis.ResizeObserver = function(cb){ this._cb = typeof cb==="function" ? cb : function(){}; this._done={}; };
  globalThis.ResizeObserver.prototype.observe = function(el){ if(!el || el._i===undefined || this._done[el._i]) return; this._done[el._i]=1; var self=this, tgt=el; setTimeout(function(){ try{ self._cb([{target:tgt, contentRect:tgt.getBoundingClientRect?tgt.getBoundingClientRect():{}, borderBoxSize:[], contentBoxSize:[]}], self); }catch(e){} },0); };
  globalThis.ResizeObserver.prototype.unobserve = function(el){ if(el && el._i!==undefined) delete this._done[el._i]; };
  globalThis.ResizeObserver.prototype.disconnect = function(){ this._done={}; };
  globalThis.MutationObserver = function(cb){ this._cb = typeof cb==="function" ? cb : function(){}; this._done={}; };
  globalThis.MutationObserver.prototype.observe = function(el){ if(!el || el._i===undefined || this._done[el._i]) return; this._done[el._i]=1; var self=this, tgt=el; setTimeout(function(){ try{ self._cb([{type:"childList", target:tgt, addedNodes:[], removedNodes:[], previousSibling:null, nextSibling:null, attributeName:null, oldValue:null}], self); }catch(e){} },0); };
  globalThis.MutationObserver.prototype.unobserve = function(el){ if(el && el._i!==undefined) delete this._done[el._i]; };
  globalThis.MutationObserver.prototype.disconnect = function(){ this._done={}; };
  globalThis.MutationObserver.prototype.takeRecords = function(){ return []; };
  globalThis.__lb_setrects = function(map, scrollY, vph){
    RECTS = map || {}; RECTMUT = SERMUT;   // the rectangles describe the DOM as of the last serialization (0 = the page before any script ran)
    if(RECTMUT === MUT && MUT > 0 && !globalThis.__lb_boxdiag_done && Object.keys(RECTS).length > 3){ globalThis.__lb_boxdiag_done = true; try{ lbBoxDiag(); }catch(e){ globalThis.console.log("boxes: diag failed " + e); } }
    var ns = parseInt(scrollY,10)||0;
    if(vph) VPH = parseInt(vph,10)||0;
    if(ns !== (SCROLLY||0)){
      SCROLLY = ns; globalThis.scrollY=ns; globalThis.pageYOffset=ns; globalThis.scrollX=0; globalThis.pageXOffset=0;
      var sev={type:"scroll", target:globalThis, bubbles:false, preventDefault:function(){}, stopPropagation:function(){}};
      (listeners.window.scroll||[]).slice().forEach(function(f){ try{ f.call(globalThis,sev); }catch(e){ globalThis.console.error(lbErrText(e)); } });
      if(typeof globalThis.onscroll==="function"){ try{ globalThis.onscroll.call(globalThis,sev); }catch(e){} }
    }
    lbIOCheck(false);
  };
  function lbEvCtor(type, opts){
    this.type=String(type); opts=opts||{};
    this.bubbles=!!opts.bubbles; this.cancelable=!!opts.cancelable; this.composed=!!opts.composed;
    this.defaultPrevented=false; this.target=null; this.currentTarget=null; this.eventPhase=0;
    this.timeStamp = Date.now ? Date.now() : 0;
    for(var k in opts){ if(!(k in this)){ try{ this[k]=opts[k]; }catch(e){} } }
  }
  lbEvCtor.prototype.preventDefault=function(){ this.defaultPrevented=true; };
  lbEvCtor.prototype.stopPropagation=function(){ this._lbStop=true; };
  lbEvCtor.prototype.stopImmediatePropagation=function(){ this._lbStop=true; this._lbStopI=true; };
  globalThis.Event = lbEvCtor;
  function lbSubEv(type, opts){ lbEvCtor.call(this, type, opts); }
  lbSubEv.prototype = Object.create(lbEvCtor.prototype); lbSubEv.prototype.constructor = lbSubEv;
  globalThis.UIEvent=lbSubEv; globalThis.MouseEvent=lbSubEv; globalThis.PointerEvent=lbSubEv;
  globalThis.KeyboardEvent=lbSubEv; globalThis.FocusEvent=lbSubEv; globalThis.InputEvent=lbSubEv; globalThis.WheelEvent=lbSubEv;
  globalThis.CustomEvent = function(type, opts){ lbEvCtor.call(this, type, opts); this.detail=(opts && ("detail" in opts)) ? opts.detail : null; };
  globalThis.CustomEvent.prototype = Object.create(lbEvCtor.prototype); globalThis.CustomEvent.prototype.constructor = globalThis.CustomEvent;
  globalThis.Node=function(){}; globalThis.Element=function(){};
  Node.prototype = NP; Object.setPrototypeOf(Element.prototype, NP); Object.setPrototypeOf(TXT, Element.prototype);
  globalThis.HTMLElement=function HTMLElement(){
    var nt = new.target;
    if(CE.pending){ var pw = CE.pending; CE.pending = null; return pw; }
    var tn = nt && CE.tags.get(nt);
    if(!tn) throw new TypeError("Illegal constructor");
    var ni = newNode(tn, ""); if(ni < 0) throw new Error("too many nodes");
    var w = wrap(ni); lbAdopt(w, ni, nt); return w;
  };
  HTMLElement.prototype = Object.create(Element.prototype); HTMLElement.prototype.constructor = HTMLElement;
  globalThis.HTMLTemplateElement=function(){}; HTMLTemplateElement.prototype = Object.create(HTMLElement.prototype);
  globalThis.HTMLSlotElement=function(){}; HTMLSlotElement.prototype = Object.create(HTMLElement.prototype);
  globalThis.Document=function(){}; Document.prototype = Object.create(Node.prototype);
  globalThis.CSSStyleSheet=function(){};
  globalThis.customElements = {
    define:function(name, ctor){
      name = String(name).toLowerCase();
      if(!/^[a-z][a-z0-9._]*-[a-z0-9._-]*$/.test(name)) throw new SyntaxError("'" + name + "' is not a valid custom element name");
      if(CE.defs[name]) throw new Error("the name \"" + name + "\" has already been used with this registry");
      if(typeof ctor !== "function") throw new TypeError("the custom element constructor must be a function");
      var oa = []; try{ var ob = ctor.observedAttributes; if(ob) oa = Array.prototype.slice.call(ob).map(String); }catch(e){ globalThis.console.error("observedAttributes <" + name + ">: " + e); }
      CE.defs[name] = {ctor:ctor, obs:oa}; CE.tags.set(ctor, name); CE.n++;
      if(globalThis.__lb_trace_cls) try{ globalThis.__lb_trace_cls(name, ctor); }catch(e){}
      lbUpgradeSubtree(0);
      var w = CE.waiters[name]; if(w){ delete CE.waiters[name]; w.forEach(function(r){ r(ctor); }); }
      lbCESchedule();
    },
    get:function(n){ var d = CE.defs[String(n).toLowerCase()]; return d ? d.ctor : undefined; },
    getName:function(c){ var t = CE.tags.get(c); return t === undefined ? null : t; },
    whenDefined:function(n){ n = String(n).toLowerCase(); if(CE.defs[n]) return Promise.resolve(CE.defs[n].ctor); return new Promise(function(r){ (CE.waiters[n] = CE.waiters[n] || []).push(r); }); },
    upgrade:function(root){ if(root && root._i !== undefined) lbUpgradeSubtree(root._i); }
  };
  globalThis.Text=function(){}; globalThis.Comment=function(){}; globalThis.DocumentFragment=function(){};
  DocumentFragment.prototype = Object.create(Node.prototype);
  globalThis.ShadowRoot=function(){}; ShadowRoot.prototype = Object.create(DocumentFragment.prototype);
  [["ELEMENT_NODE",1],["TEXT_NODE",3],["COMMENT_NODE",8],["DOCUMENT_FRAGMENT_NODE",11],["DOCUMENT_NODE",9]].forEach(function(pr){
    try{ globalThis.Node[pr[0]]=pr[1]; globalThis.Node.prototype[pr[0]]=pr[1]; }catch(e){}
  });
  EL.forEach(function(sv){ if(sv._w) lbSetProto(sv._w, sv); });
  if(!globalThis.performance) globalThis.performance={now:function(){ return Date.now?Date.now():0; }, timeOrigin:0, timing:{}, navigation:{type:0, redirectCount:0}};
  else if(!globalThis.performance.now) globalThis.performance.now=function(){ return Date.now?Date.now():0; };
  globalThis.requestAnimationFrame=function(cb){ return setTimeout(function(){ try{ cb(globalThis.performance.now()); }catch(e){} },16); };
  globalThis.cancelAnimationFrame=function(id){ clearTimeout(id); };
  if(!globalThis.queueMicrotask) globalThis.queueMicrotask=function(f){ Promise.resolve().then(function(){ f(); }); };
  globalThis.matchMedia=function(q){
    q=String(q); var m=false;
    var mm=q.match(/min-width\s*:\s*(\d+)px/); if(mm) m=(globalThis.innerWidth||0)>=parseInt(mm[1],10);
    var mx=q.match(/max-width\s*:\s*(\d+)px/); if(mx) m=(globalThis.innerWidth||0)<=parseInt(mx[1],10);
    return {matches:m, media:q, onchange:null, addEventListener:function(){}, removeEventListener:function(){}, addListener:function(){}, removeListener:function(){}, dispatchEvent:function(){ return false; }};
  };
  globalThis.getComputedStyle=function(el){
    var st=(el && el.style) ? el.style : {};
    return new Proxy({}, { get:function(t,p){
      if(p==="getPropertyValue") return function(n){ try{ return st.getPropertyValue ? st.getPropertyValue(n) : (st[String(n)]||""); }catch(e){ return ""; } };
      if(p==="cssText") return st.cssText||"";
      if(typeof p==="string"){ try{ var v=st[p]; return v===undefined?"":v; }catch(e){ return ""; } }
      return undefined;
    }});
  };
  function lbSetPath(u){
    if(!u) return;
    try{ var uu=new URL(String(u), href); href=uu.href; loc.pathname=uu.pathname; loc.search=uu.search; loc.hash=uu.hash; loc.host=uu.host; loc.hostname=uu.hostname; loc.protocol=uu.protocol; loc.origin=uu.origin; }catch(e){}
  }
  globalThis.scrollTo=function(x,y){ var yy=0; if(x && typeof x==="object") yy=(x.top!==undefined?x.top:(x.y||0)); else yy=(y===undefined?x:y); globalThis.__LB_SCROLL__=String(parseInt(yy,10)||0); };
  globalThis.scrollBy=function(x,y){ var yy=0; if(x && typeof x==="object") yy=(x.top||0); else yy=(y||0); globalThis.__LB_SCROLL__=String((parseInt(SCROLLY,10)||0)+(parseInt(yy,10)||0)); };
  globalThis.scroll=globalThis.scrollTo;
  globalThis.outerWidth=globalThis.__LB_W__||0; globalThis.outerHeight=globalThis.__LB_H__||0;
  globalThis.devicePixelRatio=1; globalThis.scrollX=0; globalThis.scrollY=0; globalThis.pageXOffset=0; globalThis.pageYOffset=0;
  globalThis.screen={width:globalThis.__LB_W__||800, height:globalThis.__LB_H__||600, availWidth:globalThis.__LB_W__||800, availHeight:globalThis.__LB_H__||600, colorDepth:24, pixelDepth:24};
  globalThis.visualViewport={width:globalThis.innerWidth||0, height:globalThis.innerHeight||0, scale:1, offsetLeft:0, offsetTop:0, pageLeft:0, pageTop:0, addEventListener:function(){}, removeEventListener:function(){}};
  globalThis.history={length:1, state:null, scrollRestoration:"auto",
    pushState:function(st,t,u){ this.state=st; lbSetPath(u); },
    replaceState:function(st,t,u){ this.state=st; lbSetPath(u); },
    back:function(){}, forward:function(){}, go:function(){}};
  function lbResolveUrl(u){
    u=String(u===undefined||u===null?"":u);
    try{ return new URL(u, href).href; }catch(e){}
    if(/^https?:\/\//i.test(u)) return u;
    var m=String(href||"").match(/^(https?:\/\/[^/?#]+)/i); var org=m?m[1]:"";
    if(u.indexOf("//")===0) return (String(href||"").indexOf("https:")===0?"https:":"http:")+u;
    if(u.charAt(0)==="/") return org+u;
    if(org){ var path=String(href||"").slice(org.length).split(/[?#]/)[0]; var dir=path.slice(0,path.lastIndexOf("/")+1); return org+dir+u; }
    return u;
  }
  document.readyState="complete"; document.visibilityState="visible"; document.hidden=false;
  document.characterSet="UTF-8"; document.compatMode="CSS1Compat"; document.defaultView=globalThis;
  document.hasFocus=function(){ return true; };
  document.createEvent=function(t){ return new globalThis.Event(String(t||"event").toLowerCase(), {bubbles:true, cancelable:true}); };
  document.execCommand=function(){ return false; };
  document.getSelection=function(){ return {toString:function(){ return ""; }, rangeCount:0, anchorNode:null, focusNode:null, removeAllRanges:function(){}, addRange:function(){}, collapse:function(){}, getRangeAt:function(){ return null; }}; };
  document.createComment=function(t){ var ni=newNode("#comment", String(t||"")); return ni>=0?wrap(ni):null; };
  document.getElementsByName=function(n){ var out=[]; lbLightTree().forEach(function(j){ var sv=EL[j]; if(sv.attrs && sv.attrs.name===String(n)) out.push(wrap(j)); }); return out; };
  document.elementFromPoint=function(x,y){
    var px=parseFloat(x)||0, py=(parseFloat(y)||0)+(SCROLLY||0), best=-1, bestArea=Infinity;
    for(var k in RECTS){ var r=RECTS[k]; if(px>=r[0] && px<r[0]+r[2] && py>=r[1] && py<r[1]+r[3]){ var a=r[2]*r[3]; if(a<bestArea){ bestArea=a; best=+k; } } }
    return best>=0 ? wrap(best) : null;
  };
  document.elementsFromPoint=function(x,y){
    var px=parseFloat(x)||0, py=(parseFloat(y)||0)+(SCROLLY||0), hits=[];
    for(var k in RECTS){ var r=RECTS[k]; if(px>=r[0] && px<r[0]+r[2] && py>=r[1] && py<r[1]+r[3]) hits.push([r[2]*r[3], +k]); }
    hits.sort(function(a2,b2){ return a2[0]-b2[0]; });
    return hits.map(function(h){ return wrap(h[1]); });
  };
  try{ Object.defineProperty(document, "cookie", {get:function(){ try{ return globalThis.__lb_cookie_get ? (globalThis.__lb_cookie_get(loc.hostname||"")||"") : ""; }catch(e){ return ""; } }, set:function(v){ try{ if(globalThis.__lb_cookie_set) globalThis.__lb_cookie_set(loc.hostname||"", String(v)); }catch(e){} }, enumerable:true, configurable:true}); }catch(e){}
  /* ---- Phase 53: fetch + XMLHttpRequest (synchronous native below) ---- */
  globalThis.Headers = function(init){
    this._m={};
    if(init){
      if(Array.isArray(init)){ for(var i=0;i<init.length;i++) if(init[i] && init[i].length>=2) this._m[String(init[i][0]).toLowerCase()]=String(init[i][1]); }
      else if(typeof init==="object"){ for(var k in init) this._m[String(k).toLowerCase()]=String(init[k]); }
    }
  };
  globalThis.Headers.prototype.get=function(k){ var v=this._m[String(k).toLowerCase()]; return v===undefined?null:v; };
  globalThis.Headers.prototype.set=function(k,v){ this._m[String(k).toLowerCase()]=String(v); };
  globalThis.Headers.prototype.append=function(k,v){ this._m[String(k).toLowerCase()]=String(v); };
  globalThis.Headers.prototype.has=function(k){ return this._m[String(k).toLowerCase()]!==undefined; };
  globalThis.Headers.prototype.delete=function(k){ delete this._m[String(k).toLowerCase()]; };
  globalThis.Headers.prototype.forEach=function(cb){ for(var k in this._m) cb(this._m[k], k, this._m); };
  function lbObjToHeaders(h){
    var o={}; if(!h) return o;
    if(h._m && typeof h.forEach==="function"){ h.forEach(function(v,k){ o[k]=v; }); return o; }
    if(Array.isArray(h)){ for(var i=0;i<h.length;i++) if(h[i] && h[i].length>=2) o[String(h[i][0])]=String(h[i][1]); return o; }
    if(typeof h==="object"){ for(var k2 in h) o[k2]=h[k2]; }
    return o;
  }
  globalThis.Request = function(input, opts){
    opts=opts||{};
    this.url = (input && typeof input==="object") ? String(input.url||"") : String(input||"");
    this.method = String(opts.method || (input && input.method) || "GET").toUpperCase();
    this.headers = new globalThis.Headers(opts.headers || (input && typeof input==="object" ? input.headers : null));
    this.body = (opts.body!==undefined && opts.body!==null) ? opts.body : ((input && typeof input==="object") ? input.body : null);
  };
  globalThis.Response = function(body, opts){
    opts=opts||{};
    this._body = (body===undefined||body===null) ? "" : String(body);
    this.status = opts.status!==undefined ? opts.status : 200;
    this.ok = this.status>=200 && this.status<300;
    this.statusText = opts.statusText||""; this.type="default"; this.url=""; this.redirected=false;
    this.headers = new globalThis.Headers(opts.headers);
  };
  globalThis.Response.prototype.text=function(){ return Promise.resolve(this._body); };
  globalThis.Response.prototype.json=function(){ var b=this._body; return Promise.resolve().then(function(){ return JSON.parse(b); }); };
  globalThis.Response.prototype.arrayBuffer=function(){ var b=this._body, ab=new ArrayBuffer(b.length), vx=new Uint8Array(ab); for(var i=0;i<b.length;i++) vx[i]=b.charCodeAt(i)&255; return Promise.resolve(ab); };
  globalThis.fetch = function(input, opts){
    opts=opts||{};
    var url="", method=opts.method||"GET", body=(opts.body!==undefined&&opts.body!==null)?String(opts.body):"", ct="", accept="";
    if(input && typeof input==="object"){
      url=String(input.url||"");
      if(!opts.method && input.method) method=input.method;
      if(body==="" && input.body!==undefined && input.body!==null){ try{ body=String(input.body); }catch(e){} }
    } else url=String(input||"");
    url=lbResolveUrl(url); method=String(method||"GET").toUpperCase();
    var hdrs=lbObjToHeaders(opts.headers || (input && typeof input==="object" ? input.headers : null));
    for(var hk in hdrs){ var lk=String(hk).toLowerCase(); if(lk==="content-type") ct=String(hdrs[hk]); else if(lk==="accept") accept=String(hdrs[hk]); }
    if(typeof globalThis.__lb_http!=="function") return Promise.reject(new Error("fetch unavailable"));
    var raw=""; try{ raw=globalThis.__lb_http(method, url, body, ct, accept)||""; }catch(e){ return Promise.reject(e); }
    var r={}; try{ r=JSON.parse(raw); }catch(e){ r={status:0, body:"", ctype:"", url:url}; }
    var bdy=(r.body!==undefined && r.body!==null) ? String(r.body) : "";
    var hmap={}; if(r.ctype) hmap["content-type"]=String(r.ctype);
    var resp={ ok:(r.status>=200 && r.status<300), status:r.status||0, statusText:"", type:"basic", url:r.url||url, redirected:false,
      headers:{ get:function(k){ var v=hmap[String(k).toLowerCase()]; return v===undefined?null:v; },
                has:function(k){ return hmap[String(k).toLowerCase()]!==undefined; },
                forEach:function(cb){ for(var kk in hmap) cb(hmap[kk], kk, hmap); } },
      text:function(){ return Promise.resolve(bdy); },
      json:function(){ return Promise.resolve().then(function(){ return JSON.parse(bdy); }); },
      arrayBuffer:function(){ var ab=new ArrayBuffer(bdy.length), vx=new Uint8Array(ab); for(var i=0;i<bdy.length;i++) vx[i]=bdy.charCodeAt(i)&255; return Promise.resolve(ab); },
      blob:function(){ return Promise.resolve({size:bdy.length, type:String(r.ctype||""), text:function(){ return Promise.resolve(bdy); }}); },
      clone:function(){ return resp; } };
    return Promise.resolve(resp);
  };
  globalThis.XMLHttpRequest = function(){
    this.readyState=0; this.status=0; this.statusText=""; this.responseText=""; this.response="";
    this.responseType=""; this.responseURL=""; this.timeout=0; this.withCredentials=false;
    this._m="GET"; this._u=""; this._h={}; this._rh=null; this._ls={};
    this.onreadystatechange=null; this.onload=null; this.onerror=null; this.onloadend=null; this.ontimeout=null; this.onabort=null; this.onprogress=null;
  };
  (function(){
    var P=globalThis.XMLHttpRequest.prototype, C=globalThis.XMLHttpRequest;
    C.UNSENT=0; C.OPENED=1; C.HEADERS_RECEIVED=2; C.LOADING=3; C.DONE=4;
    P.UNSENT=0; P.OPENED=1; P.HEADERS_RECEIVED=2; P.LOADING=3; P.DONE=4;
    function fire(self, type){
      var ev={type:type, target:self, currentTarget:self, bubbles:false, cancelable:false, defaultPrevented:false,
              preventDefault:function(){}, stopPropagation:function(){}};
      (self._ls[type]||[]).slice().forEach(function(f){ try{ f.call(self,ev); }catch(e){} });
      var prop=self["on"+type]; if(typeof prop==="function"){ try{ prop.call(self,ev); }catch(e){} }
      var rs=self["onreadystatechange"]; if(type==="readystatechange" && typeof rs==="function"){ try{ rs.call(self,ev); }catch(e){} }
    }
    P.open=function(m,u){ this._m=String(m||"GET").toUpperCase(); this._u=lbResolveUrl(u||""); this.readyState=1; fire(this,"readystatechange"); };
    P.setRequestHeader=function(k,v){ this._h[String(k).toLowerCase()]=String(v); };
    P.getResponseHeader=function(k){ return (this._rh && this._rh[String(k).toLowerCase()]!==undefined) ? this._rh[String(k).toLowerCase()] : null; };
    P.getAllResponseHeaders=function(){ var s2=""; if(this._rh){ for(var k in this._rh) s2+=k+": "+this._rh[k]+"\r\n"; } return s2; };
    P.addEventListener=function(t,f){ (this._ls[String(t)]=this._ls[String(t)]||[]).push(f); };
    P.removeEventListener=function(t,f){ var a=this._ls[String(t)]; if(a){ var p2=a.indexOf(f); if(p2>=0) a.splice(p2,1); } };
    P.dispatchEvent=function(ev){ if(ev && ev.type){ if(!ev.target) ev.target=this; fire(this, ev.type); return !ev.defaultPrevented; } return false; };
    P.abort=function(){ this.readyState=0; };
    P.overrideMimeType=function(){};
    P.send=function(body){
      var bd=(body!==undefined && body!==null) ? String(body) : "";
      if(typeof globalThis.__lb_http!=="function"){ this.readyState=4; fire(this,"readystatechange"); fire(this,"error"); fire(this,"loadend"); return; }
      this.readyState=2; fire(this,"readystatechange");
      this.readyState=3; fire(this,"readystatechange");
      var raw=""; try{ raw=globalThis.__lb_http(this._m, this._u, bd, this._h["content-type"]||"", this._h["accept"]||"")||""; }
      catch(e){ this.readyState=4; fire(this,"readystatechange"); fire(this,"error"); fire(this,"loadend"); return; }
      var r={}; try{ r=JSON.parse(raw); }catch(e){ r={status:0, body:""}; }
      this.status=r.status||0; this.statusText="";
      this.responseText=(r.body!==undefined && r.body!==null) ? String(r.body) : "";
      this.responseURL=r.url||this._u;
      this._rh={}; if(r.ctype) this._rh["content-type"]=String(r.ctype);
      if(this.responseType==="json"){ try{ this.response=JSON.parse(this.responseText); }catch(e){ this.response=null; } }
      else if(this.responseType==="arraybuffer"){ var ab=new ArrayBuffer(this.responseText.length), vx=new Uint8Array(ab); for(var i=0;i<this.responseText.length;i++) vx[i]=this.responseText.charCodeAt(i)&255; this.response=ab; }
      else this.response=this.responseText;
      this.readyState=4; fire(this,"readystatechange"); fire(this,"load"); fire(this,"loadend");
    };
  })();
  globalThis.__lb_dispatch = function(type){
    var ev = {type:type, target:globalThis.document, bubbles:false, preventDefault:function(){}, stopPropagation:function(){}};
    (listeners.window[type]||[]).slice().forEach(function(f){ try{ f(ev); }catch(e){ globalThis.console.error(lbErrText(e)); } });
    (listeners.document[type]||[]).slice().forEach(function(f){ try{ f(ev); }catch(e){ globalThis.console.error(lbErrText(e)); } });
    var prop = globalThis["on"+type]; if(typeof prop==="function") try{ prop(ev); }catch(e){ globalThis.console.error(lbErrText(e)); }
  };
  globalThis.__lb_click = function(idx){
    var handled=false, stop=false;
    if(idx===undefined||idx===null||idx<0||idx>=EL.length) return {handled:false, prevented:false};
    var ev={type:"click", target:wrap(idx), currentTarget:null, bubbles:true, defaultPrevented:false,
      preventDefault:function(){ ev.defaultPrevented=true; },
      stopPropagation:function(){ stop=true; },
      stopImmediatePropagation:function(){ stop=true; }};
    var p=idx;
    while(p>=0 && !stop){
      var s=EL[p], o=wrap(p); ev.currentTarget=o;
      var ls=(s._ls&&s._ls.click||[]).slice();
      for(var i=0;i<ls.length;i++){ handled=true; try{ ls[i].call(o,ev); }catch(e){ globalThis.console.error(lbErrText(e)); } if(stop) break; }
      if(!stop && s.attrs && s.attrs.onclick!==undefined){ handled=true; try{ var r=new Function("event", s.attrs.onclick).call(o,ev); if(r===false) ev.preventDefault(); }catch(e){ globalThis.console.error(lbErrText(e)); } }
      p=s.parent;
    }
    if(!stop){
      var dl=(listeners.document.click||[]).slice();
      for(var i2=0;i2<dl.length;i2++){ handled=true; try{ dl[i2].call(globalThis.document,ev); }catch(e){ globalThis.console.error(lbErrText(e)); } }
      var wl=(listeners.window.click||[]).slice();
      for(var i3=0;i3<wl.length;i3++){ handled=true; try{ wl[i3].call(globalThis,ev); }catch(e){ globalThis.console.error(lbErrText(e)); } }
      if(typeof globalThis.onclick==="function"){ handled=true; try{ globalThis.onclick.call(globalThis,ev); }catch(e){ globalThis.console.error(lbErrText(e)); } }
    }
    return {handled:handled, prevented:ev.defaultPrevented};
  };

  // ---- compatibility layer (Phase 6): APIs that frameworks assume exist. Each is only added when missing.
  (function(){
    var G = globalThis, noop = function(){};
    function def(n, v){ if(typeof G[n] === "undefined") G[n] = v; }
    function nf(C){ return function(){ var o = Object.create(C.prototype); var r = C.apply(o, arguments); return (r && typeof r === "object") ? r : o; }; }
    // --- constructors for pixels/media/options
    def("Image", function Image(w, h){ var e = G.document.createElement("img"); if(w !== undefined) e.setAttribute("width", String(w)); if(h !== undefined) e.setAttribute("height", String(h)); return e; });
    def("Audio", function Audio(src){ var e = G.document.createElement("audio"); if(src) e.setAttribute("src", String(src)); e.play = function(){ return Promise.resolve(); }; e.pause = noop; return e; });
    def("Option", function Option(t, v){ var e = G.document.createElement("option"); if(t !== undefined) e.textContent = String(t); if(v !== undefined) e.setAttribute("value", String(v)); return e; });
    // --- timing
    def("requestIdleCallback", function(cb){ return G.setTimeout(function(){ cb({didTimeout:false, timeRemaining:function(){ return 10; }}); }, 1); });
    def("cancelIdleCallback", function(id){ G.clearTimeout(id); });
    // --- data helpers
    def("structuredClone", function sc(v, seen){
      seen = seen || new Map();
      if(v === null || typeof v !== "object"){ if(typeof v === "function" || typeof v === "symbol") throw new DOMException("value could not be cloned", "DataCloneError"); return v; }
      if(seen.has(v)) return seen.get(v);
      var r;
      if(v instanceof Date) return new Date(v.getTime());
      if(v instanceof RegExp) return new RegExp(v.source, v.flags);
      if(v instanceof Map){ r = new Map(); seen.set(v, r); v.forEach(function(x, k){ r.set(sc(k, seen), sc(x, seen)); }); return r; }
      if(v instanceof Set){ r = new Set(); seen.set(v, r); v.forEach(function(x){ r.add(sc(x, seen)); }); return r; }
      if(v instanceof ArrayBuffer) return v.slice(0);
      if(ArrayBuffer.isView(v)) return new v.constructor(v);
      r = Array.isArray(v) ? [] : {}; seen.set(v, r);
      Object.keys(v).forEach(function(k){ r[k] = sc(v[k], seen); });
      return r;
    });
    function TE(){} TE.prototype.encoding = "utf-8";
    TE.prototype.encode = function(str){ var b = unescape(encodeURIComponent(String(str === undefined ? "" : str))), a = new Uint8Array(b.length); for(var i = 0; i < b.length; i++) a[i] = b.charCodeAt(i); return a; };
    function TD(l, o){ this.encoding = "utf-8"; this.fatal = !!(o && o.fatal); this.ignoreBOM = false; }
    TD.prototype.decode = function(buf){
      if(!buf) return "";
      var u = (buf instanceof ArrayBuffer) ? new Uint8Array(buf) : new Uint8Array(buf.buffer, buf.byteOffset || 0, buf.byteLength), s2 = "";
      for(var i = 0; i < u.length; i += 8192) s2 += String.fromCharCode.apply(null, u.subarray(i, i + 8192));
      try{ return decodeURIComponent(escape(s2)); }catch(e){ return s2; }
    };
    def("TextEncoder", TE); def("TextDecoder", TD);
    // --- abort
    function AbortSignal(){ this.aborted = false; this.reason = undefined; this._l = []; this.onabort = null; }
    AbortSignal.prototype.addEventListener = function(t, f){ if(t === "abort" && f) this._l.push(f); };
    AbortSignal.prototype.removeEventListener = function(t, f){ var i = this._l.indexOf(f); if(i >= 0) this._l.splice(i, 1); };
    AbortSignal.prototype.dispatchEvent = function(){ return true; };
    AbortSignal.prototype.throwIfAborted = function(){ if(this.aborted) throw this.reason; };
    AbortSignal.prototype._do = function(r){
      if(this.aborted) return; this.aborted = true;
      this.reason = r === undefined ? new DOMException("signal is aborted without reason", "AbortError") : r;
      var ev = {type:"abort", target:this}, self = this;
      if(typeof this.onabort === "function") try{ this.onabort(ev); }catch(e){}
      this._l.slice().forEach(function(f){ try{ if(typeof f === "function") f.call(self, ev); else f.handleEvent(ev); }catch(e){} });
    };
    AbortSignal.abort = function(r){ var sg = new AbortSignal(); sg._do(r); return sg; };
    AbortSignal.timeout = function(ms){ var sg = new AbortSignal(); G.setTimeout(function(){ sg._do(new DOMException("signal timed out", "TimeoutError")); }, ms); return sg; };
    function AbortController(){ this.signal = new AbortSignal(); }
    AbortController.prototype.abort = function(r){ this.signal._do(r); };
    def("AbortSignal", AbortSignal); def("AbortController", AbortController);
    // --- blobs and forms
    function Blob(parts, o){ var t = ""; (parts || []).forEach(function(p){ t += (typeof p === "string") ? p : ((p && p._t !== undefined) ? p._t : String(p)); }); this._t = t; this.type = (o && o.type) ? String(o.type).toLowerCase() : ""; this.size = unescape(encodeURIComponent(t)).length; }
    Blob.prototype.text = function(){ return Promise.resolve(this._t); };
    Blob.prototype.arrayBuffer = function(){ return Promise.resolve(new TE().encode(this._t).buffer); };
    Blob.prototype.slice = function(a, b, t){ return new Blob([this._t.slice(a, b)], {type:t || this.type}); };
    function File(parts, name, o){ Blob.call(this, parts, o); this.name = String(name); this.lastModified = (o && o.lastModified) || Date.now(); }
    File.prototype = Object.create(Blob.prototype);
    function FormData(){ this._e = []; }
    FormData.prototype.append = function(k, v){ this._e.push([String(k), v]); };
    FormData.prototype.set = function(k, v){ k = String(k); var d = false; this._e = this._e.filter(function(e){ if(e[0] !== k) return true; if(!d){ e[1] = v; d = true; return true; } return false; }); if(!d) this._e.push([k, v]); };
    FormData.prototype.get = function(k){ k = String(k); for(var i = 0; i < this._e.length; i++) if(this._e[i][0] === k) return this._e[i][1]; return null; };
    FormData.prototype.getAll = function(k){ k = String(k); return this._e.filter(function(e){ return e[0] === k; }).map(function(e){ return e[1]; }); };
    FormData.prototype.has = function(k){ return this.get(k) !== null; };
    FormData.prototype["delete"] = function(k){ k = String(k); this._e = this._e.filter(function(e){ return e[0] !== k; }); };
    FormData.prototype.forEach = function(f, t){ this._e.forEach(function(e){ f.call(t, e[1], e[0]); }); };
    FormData.prototype.entries = function(){ return this._e.map(function(e){ return [e[0], e[1]]; })[Symbol.iterator](); };
    FormData.prototype.keys = function(){ return this._e.map(function(e){ return e[0]; })[Symbol.iterator](); };
    FormData.prototype.values = function(){ return this._e.map(function(e){ return e[1]; })[Symbol.iterator](); };
    FormData.prototype[Symbol.iterator] = FormData.prototype.entries;
    function FileReader(){ this.result = null; this.onload = null; this.onerror = null; }
    FileReader.prototype.readAsText = function(b){ var s2 = this; G.setTimeout(function(){ s2.result = b._t; if(s2.onload) s2.onload({target:s2}); }, 0); };
    def("Blob", Blob); def("File", File); def("FormData", FormData); def("FileReader", FileReader);
    // --- Intl (basic English formatting so locale code does not crash)
    if(typeof G.Intl === "undefined"){
      var MON = ["Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"];
      var NF = function(l, o){ if(!(this instanceof NF)) return new NF(l, o); o = o || {}; this._o = o; };
      NF.prototype.format = function(n){ n = Number(n); var o = this._o; if(o.style === "percent") return Math.round(n * 100) + "%"; var md = o.maximumFractionDigits, str = md !== undefined ? n.toFixed(md) : String(n); if(md !== undefined && o.minimumFractionDigits === undefined) str = String(parseFloat(str)); var pp = str.split("."); pp[0] = pp[0].replace(/\B(?=(\d{3})+(?!\d))/g, ","); return pp.join("."); };
      NF.prototype.formatToParts = function(n){ return [{type:"integer", value:this.format(n)}]; };
      NF.prototype.resolvedOptions = function(){ return {locale:"en-US", numberingSystem:"latn"}; };
      var DF = function(l, o){ if(!(this instanceof DF)) return new DF(l, o); this._o = o || {}; };
      DF.prototype.format = function(d){ var x = d === undefined ? new Date() : new Date(d); return MON[x.getUTCMonth()] + " " + x.getUTCDate() + ", " + x.getUTCFullYear(); };
      DF.prototype.formatToParts = function(d){ return [{type:"literal", value:this.format(d)}]; };
      DF.prototype.resolvedOptions = function(){ return {locale:"en-US", timeZone:"UTC", calendar:"gregory", numberingSystem:"latn"}; };
      var PR = function(){ if(!(this instanceof PR)) return new PR(); }; PR.prototype.select = function(n){ return Number(n) === 1 ? "one" : "other"; }; PR.prototype.resolvedOptions = function(){ return {locale:"en-US"}; };
      var CO = function(){ if(!(this instanceof CO)) return new CO(); this.compare = function(a, b){ return String(a).localeCompare(String(b)); }; };
      var RT = function(){ if(!(this instanceof RT)) return new RT(); }; RT.prototype.format = function(v, u){ v = Number(v); u = String(u).replace(/s$/, ""); var a = Math.abs(v); return v < 0 ? a + " " + u + (a === 1 ? "" : "s") + " ago" : "in " + a + " " + u + (a === 1 ? "" : "s"); };
      var LF = function(){ if(!(this instanceof LF)) return new LF(); }; LF.prototype.format = function(a){ a = Array.from(a); if(a.length < 2) return a.join(""); if(a.length === 2) return a[0] + " and " + a[1]; return a.slice(0, -1).join(", ") + ", and " + a[a.length - 1]; };
      var DN = function(){ if(!(this instanceof DN)) return new DN(); }; DN.prototype.of = function(c){ return String(c); };
      G.Intl = {NumberFormat:NF, DateTimeFormat:DF, PluralRules:PR, Collator:CO, RelativeTimeFormat:RT, ListFormat:LF, DisplayNames:DN, getCanonicalLocales:function(l){ return Array.isArray(l) ? l : (l ? [l] : []); }, supportedValuesOf:function(){ return []; }};
    }
    def("crypto", {getRandomValues:function(a){ var m = Math.pow(2, 8 * (a.BYTES_PER_ELEMENT || 1)); for(var i = 0; i < a.length; i++) a[i] = Math.floor(Math.random() * m); return a; },
      randomUUID:function(){ return "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx".replace(/[xy]/g, function(c){ var r = Math.random() * 16 | 0; return (c === "x" ? r : (r & 3 | 8)).toString(16); }); }});
    // --- messaging
    G.dispatchEvent = function(ev){ if(!ev || !ev.type) return false; if(!ev.target) ev.target = G; ev._lbWin = true; return lbFire(-1, ev, false); };
    def("postMessage", function(m){ G.setTimeout(function(){ lbFire(-1, {type:"message", data:m, origin:(G.location && G.location.origin) || "", source:G, _lbWin:true}, false); }, 0); });
    def("MessageChannel", function MessageChannel(){
      function Port(){ this.onmessage = null; this._l = []; this._o = null; }
      Port.prototype.postMessage = function(m){ var o = this._o; G.setTimeout(function(){ var ev = {type:"message", data:m, target:o}; if(typeof o.onmessage === "function") o.onmessage(ev); o._l.slice().forEach(function(f){ try{ if(typeof f === "function") f(ev); else f.handleEvent(ev); }catch(e){} }); }, 0); };
      Port.prototype.addEventListener = function(t, f){ if(t === "message") this._l.push(f); };
      Port.prototype.removeEventListener = function(t, f){ var i = this._l.indexOf(f); if(i >= 0) this._l.splice(i, 1); };
      Port.prototype.start = noop; Port.prototype.close = noop;
      this.port1 = new Port(); this.port2 = new Port(); this.port1._o = this.port2; this.port2._o = this.port1;
    });
    def("BroadcastChannel", function BroadcastChannel(n){ this.name = String(n); this.onmessage = null; this.postMessage = noop; this.close = noop; this.addEventListener = noop; this.removeEventListener = noop; });
    def("PerformanceObserver", (function(){ function PO(cb){ this._cb = cb; } PO.prototype.observe = noop; PO.prototype.disconnect = noop; PO.prototype.takeRecords = function(){ return []; }; PO.supportedEntryTypes = []; return PO; })());
    if(G.performance){
      var P = G.performance, ent = function(n, t){ return {name:String(n), entryType:t, startTime:P.now ? P.now() : 0, duration:0}; };
      if(!P.mark) P.mark = function(n){ return ent(n, "mark"); };
      if(!P.measure) P.measure = function(n){ return ent(n, "measure"); };
      ["getEntries", "getEntriesByType", "getEntriesByName"].forEach(function(m){ if(!P[m]) P[m] = function(){ return []; }; });
      ["clearMarks", "clearMeasures", "clearResourceTimings", "setResourceTimingBufferSize"].forEach(function(m){ if(!P[m]) P[m] = noop; });
      if(!P.timing) P.timing = {navigationStart:Date.now()};
      if(!P.toJSON) P.toJSON = function(){ return {}; };
    }
    // --- window-level odds and ends
    if(typeof G.name === "undefined") G.name = "";
    ["parent", "top", "frames", "opener"].forEach(function(k){ if(typeof G[k] === "undefined") G[k] = (k === "opener") ? null : G; });
    def("length", 0); def("closed", false); def("isSecureContext", true);
    if(typeof G.origin === "undefined") Object.defineProperty(G, "origin", {get:function(){ return G.location ? G.location.origin : ""; }, configurable:true});
    def("open", function(){ return null; });
    ["close", "focus", "blur", "print", "stop", "find"].forEach(function(k){ def(k, noop); });
    def("confirm", function(){ return false; }); def("prompt", function(){ return null; });
    def("reportError", function(e){ G.console.error(String(e)); });
    def("getSelection", function(){ return {rangeCount:0, isCollapsed:true, anchorNode:null, focusNode:null, removeAllRanges:noop, addRange:noop, collapse:noop, toString:function(){ return ""; }}; });
    def("CSS", {supports:function(){ return false; }, escape:function(x){ return String(x).replace(/[^a-zA-Z0-9_-]/g, function(c){ return "\\" + c; }); }});
    def("NodeFilter", {SHOW_ALL:0xFFFFFFFF, SHOW_ELEMENT:1, SHOW_ATTRIBUTE:2, SHOW_TEXT:4, SHOW_COMMENT:128, SHOW_DOCUMENT:256, SHOW_DOCUMENT_FRAGMENT:1024, FILTER_ACCEPT:1, FILTER_REJECT:2, FILTER_SKIP:3});
    def("DOMRect", function DOMRect(x, y, w, h){ this.x = this.left = +x || 0; this.y = this.top = +y || 0; this.width = +w || 0; this.height = +h || 0; this.right = this.x + this.width; this.bottom = this.y + this.height; });
    def("NodeList", function NodeList(){}); def("HTMLCollection", function HTMLCollection(){});
    def("CSSStyleDeclaration", function CSSStyleDeclaration(){}); def("CSSRule", function CSSRule(){});
    def("Selection", function Selection(){});
    function Range(){ this.collapsed = true; this.commonAncestorContainer = null; this.startContainer = null; this.endContainer = null; this.startOffset = 0; this.endOffset = 0; }
    ["setStart", "setEnd", "setStartBefore", "setStartAfter", "setEndBefore", "setEndAfter", "selectNode", "selectNodeContents", "collapse", "detach", "deleteContents"].forEach(function(m){ Range.prototype[m] = noop; });
    Range.prototype.cloneRange = function(){ return new Range(); };
    Range.prototype.getBoundingClientRect = function(){ return new G.DOMRect(0, 0, 0, 0); };
    Range.prototype.getClientRects = function(){ return []; };
    Range.prototype.toString = function(){ return ""; };
    Range.prototype.createContextualFragment = function(h){ var f = G.document.createDocumentFragment(), t = G.document.createElement("div"); t.innerHTML = String(h); while(t.firstChild) f.appendChild(t.firstChild); return f; };
    def("Range", Range);
    function DOMParser(){}
    DOMParser.prototype.parseFromString = function(str){
      var D = G.document, c = D.createElement("div"); c.innerHTML = String(str);
      return {nodeType:9, documentElement:c, body:c, head:D.createElement("div"), title:"", querySelector:function(q){ return c.querySelector(q); }, querySelectorAll:function(q){ return c.querySelectorAll(q); },
        getElementById:function(id){ return c.querySelector("#" + id); }, getElementsByTagName:function(t){ return c.getElementsByTagName(t); }, createElement:function(t){ return D.createElement(t); }, createTextNode:function(t){ return D.createTextNode(t); }};
    };
    def("DOMParser", DOMParser);
    def("XMLSerializer", function XMLSerializer(){ this.serializeToString = function(n){ return n && n.outerHTML !== undefined ? n.outerHTML : ""; }; });
    // --- element classes (instanceof checks) and per-tag prototypes
    var HP = G.HTMLElement.prototype;
    function mkcls(name, tags, base){ if(typeof G[name] !== "undefined") return G[name]; var F = function(){ throw new TypeError("Illegal constructor"); }; F.prototype = Object.create(base || HP); F.prototype.constructor = F; G[name] = F; tags.forEach(function(t){ LBTAGPROTO[t] = F.prototype; }); return F; }
    [["HTMLInputElement","input"],["HTMLButtonElement","button"],["HTMLAnchorElement","a"],["HTMLImageElement","img"],["HTMLFormElement","form"],["HTMLIFrameElement","iframe"],["HTMLDialogElement","dialog"],["HTMLStyleElement","style"],["HTMLScriptElement","script"],["HTMLLinkElement","link"],["HTMLSelectElement","select"],["HTMLTextAreaElement","textarea"],["HTMLOptionElement","option"],["HTMLLabelElement","label"],["HTMLCanvasElement","canvas"],["HTMLVideoElement","video"],["HTMLAudioElement","audio"],["HTMLDivElement","div"],["HTMLSpanElement","span"],["HTMLParagraphElement","p"],["HTMLUListElement","ul"],["HTMLOListElement","ol"],["HTMLLIElement","li"],["HTMLBodyElement","body"],["HTMLHtmlElement","html"],["HTMLHeadElement","head"],["HTMLTableElement","table"],["HTMLMetaElement","meta"]].forEach(function(x){ mkcls(x[0], [x[1]]); });
    mkcls("HTMLHeadingElement", ["h1", "h2", "h3", "h4", "h5", "h6"]);
    var SVGE = mkcls("SVGElement", ["g", "path", "circle", "rect", "line", "polyline", "polygon", "ellipse", "defs", "use", "symbol", "text", "tspan", "clippath", "mask", "lineargradient", "radialgradient", "stop", "title", "desc"], Object.getPrototypeOf(HP));
    var SVGS = mkcls("SVGSVGElement", ["svg"], SVGE.prototype);
    if(typeof G.HTMLTemplateElement === "function") LBTAGPROTO["template"] = G.HTMLTemplateElement.prototype;
    if(typeof G.HTMLSlotElement === "function") LBTAGPROTO["slot"] = G.HTMLSlotElement.prototype;
    EL.forEach(function(sv){ if(sv._w) lbSetProto(sv._w, sv); });
    // --- more Node/Element members, shared by every wrapper
    Object.assign(NP, {
      hasChildNodes:function(){ var q = EL[this._i]; return (q.kids || []).length > 0 || ((q._own || "") !== "" && q.tag.charAt(0) !== "#"); },
      replaceChildren:function(){ var i = this._i, kk = (EL[i].kids || []).slice(); kk.forEach(function(k){ detach(k); }); EL[i]._own = ""; this.append.apply(this, arguments); markDirty(); },
      isSameNode:function(o){ return o === this; },
      isEqualNode:function(o){ return !!o && o._i !== undefined && serNode(this._i, 0).replace(/ data-lb-el="\d+"/g, "") === serNode(o._i, 0).replace(/ data-lb-el="\d+"/g, ""); },
      compareDocumentPosition:function(o){ if(o === this) return 0; if(this.contains(o)) return 20; if(o && o.contains && o.contains(this)) return 10; return 4; },
      normalize:noop,
      getAttributeNode:function(n){ var v = this.getAttribute(n); return v === null ? null : {name:String(n).toLowerCase(), value:v, nodeValue:v, specified:true}; },
      setAttributeNode:function(a){ this.setAttribute(a.name, a.value); return null; },
      setAttributeNS:function(ns, n, v){ this.setAttribute(n, v); }, getAttributeNS:function(ns, n){ return this.getAttribute(n); },
      removeAttributeNS:function(ns, n){ this.removeAttribute(n); }, hasAttributeNS:function(ns, n){ return this.hasAttribute(n); },
      animate:function(){ return {finished:Promise.resolve(), ready:Promise.resolve(), playState:"finished", currentTime:0, onfinish:null, cancel:noop, finish:noop, play:noop, pause:noop, reverse:noop, commitStyles:noop, addEventListener:noop, removeEventListener:noop}; },
      getAnimations:function(){ return []; },
      scroll:noop, scrollTo:noop, scrollBy:noop, scrollIntoViewIfNeeded:function(){ this.scrollIntoView(); },
      requestFullscreen:function(){ return Promise.resolve(); }, setPointerCapture:noop, releasePointerCapture:noop, hasPointerCapture:function(){ return false; },
      checkVisibility:function(){ return true; }, showPopover:noop, hidePopover:noop, togglePopover:function(){ return false; },
      insertAdjacentText:function(pos, t){ this.insertAdjacentHTML(pos, escText(String(t))); },
      getHTML:function(){ return this.innerHTML; },
      attachInternals:function(){ return {setFormValue:noop, setValidity:noop, checkValidity:function(){ return true; }, reportValidity:function(){ return true; }, form:null, labels:[], states:new Set(), shadowRoot:null, role:null}; },
      matches_:noop
    });
    delete NP.matches_;
    if(!NP.webkitMatchesSelector) NP.webkitMatchesSelector = function(sel){ return this.matches(sel); };
    NP.scrollTop = 0; NP.scrollLeft = 0; NP.clientTop = 0; NP.clientLeft = 0; NP.offsetParent = null; NP.assignedSlot = null; NP.prefix = null;
    NP.namespaceURI = "http://www.w3.org/1999/xhtml"; NP.contentEditable = "inherit"; NP.isContentEditable = false; NP.accessKey = ""; NP.draggable = false; NP.spellcheck = true;
    function reflect(prop, attr, dflt){ Object.defineProperty(NP, prop, {get:function(){ var v = EL[this._i].attrs[attr]; return v === undefined ? dflt : v; }, set:function(v){ this.setAttribute(attr, v); }, configurable:true, enumerable:true}); }
    reflect("lang", "lang", ""); reflect("dir", "dir", ""); reflect("slot", "slot", ""); reflect("role", "role", null);
    Object.defineProperty(NP, "tabIndex", {get:function(){ var v = EL[this._i].attrs.tabindex; return v === undefined ? ((/^(a|button|input|select|textarea)$/.test(EL[this._i].tag)) ? 0 : -1) : (parseInt(v, 10) || 0); }, set:function(v){ this.setAttribute("tabindex", v); }, configurable:true, enumerable:true});
    Object.defineProperty(NP, "inert", {get:function(){ return EL[this._i].attrs.inert !== undefined; }, set:function(v){ this.toggleAttribute("inert", !!v); }, configurable:true, enumerable:true});
    Object.defineProperty(NP, "localName", {get:function(){ return EL[this._i].tag; }, configurable:true, enumerable:true});
    Object.defineProperty(NP, "outerText", {get:function(){ return this.innerText; }, set:function(v){ this.innerText = v; }, configurable:true, enumerable:true});
    // --- document / location / navigator additions (lazy getters, they read the page's current address)
    var D = G.document;
    function dget(n, f){ if(typeof D[n] === "undefined") Object.defineProperty(D, n, {get:f, configurable:true, enumerable:true}); }
    dget("referrer", function(){ return ""; }); dget("domain", function(){ return G.location.hostname; }); dget("URL", function(){ return G.location.href; }); dget("baseURI", function(){ var b = D.querySelector("base[href]"); if(b){ try{ return new G.URL(b.getAttribute("href"), G.location.href).href; }catch(e){} } return G.location.href; });
    dget("contentType", function(){ return "text/html"; }); dget("activeElement", function(){ return D.body; }); dget("scrollingElement", function(){ return D.documentElement; });
    dget("styleSheets", function(){ return []; }); dget("adoptedStyleSheets", function(){ return []; }); dget("doctype", function(){ return {name:"html", nodeType:10}; });
    dget("forms", function(){ return D.querySelectorAll("form"); }); dget("images", function(){ return D.querySelectorAll("img"); }); dget("links", function(){ return D.querySelectorAll("a[href]"); }); dget("scripts", function(){ return D.querySelectorAll("script"); });
    dget("fonts", function(){ return {ready:Promise.resolve(), status:"loaded", size:0, load:function(){ return Promise.resolve([]); }, check:function(){ return true; }, add:noop, delete:function(){ return false; }, forEach:noop, addEventListener:noop, removeEventListener:noop}; });
    if(typeof D.dir === "undefined") D.dir = ""; if(typeof D.lastModified === "undefined") D.lastModified = ""; if(typeof D.designMode === "undefined") D.designMode = "off";
    if(typeof D.fullscreenElement === "undefined") D.fullscreenElement = null;
    if(typeof D.getRootNode !== "function") D.getRootNode = function(){ return D; };
    // --- <a>/<area> URL properties (href resolves against <base>, as in a browser)
    var oldHref = Object.getOwnPropertyDescriptor(NP, "href");
    function isLinkTag(t){ return t === "a" || t === "area"; }
    function urlOf(self){ var raw = EL[self._i].attrs.href; if(raw === undefined) return null; try{ return new G.URL(raw, D.baseURI); }catch(e){ return null; } }
    Object.defineProperty(NP, "href", {get:function(){ var t = EL[this._i].tag; if(t === "a" || t === "area" || t === "link" || t === "base"){ var u = urlOf(this); return u ? u.href : (EL[this._i].attrs.href || ""); } return oldHref.get.call(this); }, set:function(v){ oldHref.set.call(this, v); }, configurable:true, enumerable:true});
    ["protocol", "host", "hostname", "port", "pathname", "search", "hash", "origin"].forEach(function(k){
      Object.defineProperty(NP, k, {get:function(){ if(!isLinkTag(EL[this._i].tag)) return undefined; var u = urlOf(this); return u ? u[k] : ""; },
        set:function(v){ if(!isLinkTag(EL[this._i].tag)) return; var u = urlOf(this); if(!u || k === "origin") return; var h = u.href, nu;
          try{ if(k === "pathname") nu = u.origin + (String(v).charAt(0) === "/" ? "" : "/") + v + u.search + u.hash; else if(k === "search") nu = u.origin + u.pathname + (v && String(v).charAt(0) !== "?" ? "?" : "") + v + u.hash; else if(k === "hash") nu = u.origin + u.pathname + u.search + (v && String(v).charAt(0) !== "#" ? "#" : "") + v; else return; this.setAttribute("href", nu); }catch(e){} },
        configurable:true, enumerable:true});
    });
    ["username", "password"].forEach(function(k){ Object.defineProperty(NP, k, {get:function(){ return isLinkTag(EL[this._i].tag) ? "" : undefined; }, set:noop, configurable:true, enumerable:true}); });
    if(!D.querySelector("script") && D.head){ var se = D.createElement("script"); D.head.appendChild(se); }
    // document.implementation: jQuery and friends build scratch documents with it
    if(typeof D.implementation === "undefined") D.implementation = {
      hasFeature:function(){ return true; },
      createHTMLDocument:function(title){
        var html = D.createElement("html"), head = D.createElement("head"), body = D.createElement("body"), t = D.createElement("title");
        t.textContent = String(title === undefined ? "" : title); head.appendChild(t); html.appendChild(head); html.appendChild(body);
        var doc = {nodeType:9, nodeName:"#document", documentElement:html, head:head, body:body, title:t.textContent, readyState:"complete", defaultView:null, ownerDocument:null, implementation:D.implementation,
          createElement:function(n){ return D.createElement(n); }, createElementNS:function(ns, n){ return D.createElementNS(ns, n); }, createTextNode:function(x){ return D.createTextNode(x); }, createComment:function(x){ return D.createComment(x); },
          createDocumentFragment:function(){ return D.createDocumentFragment(); }, importNode:function(n, d){ return n.cloneNode(!!d); }, adoptNode:function(n){ return n; },
          querySelector:function(q){ return html.querySelector(q); }, querySelectorAll:function(q){ return html.querySelectorAll(q); }, getElementById:function(id){ return html.querySelector("#" + id); },
          getElementsByTagName:function(n){ return html.getElementsByTagName(n); }, contains:function(n){ return html.contains(n); }};
        return doc;
      },
      createDocument:function(){ return D.implementation.createHTMLDocument(""); }
    };
    if(typeof D.createRange !== "function") D.createRange = function(){ return new G.Range(); };
    ["write", "writeln", "open", "close", "exitFullscreen"].forEach(function(m){ if(typeof D[m] !== "function") D[m] = noop; });
    if(typeof D.contains !== "function") D.contains = function(n){ return !!n && (n === D || D.documentElement.contains(n)); };
    if(typeof D.createAttribute !== "function") D.createAttribute = function(n){ return {name:String(n).toLowerCase(), value:""}; };
    if(G.location && typeof G.location.port === "undefined"){ try{ G.location.port = String(G.location.host || "").split(":")[1] || ""; }catch(e){} }
    if(G.navigator){ if(typeof G.navigator.sendBeacon !== "function") G.navigator.sendBeacon = function(){ return true; }; if(typeof G.navigator.deviceMemory === "undefined") G.navigator.deviceMemory = 1; }
  })();


  // ---- tracing (for device logs). Everything here only *logs*; it never changes behaviour.
  (function(){
    var G = globalThis, log = function(m){ try{ G.console.log("trace " + m); }catch(e){} };
    function stk(e){ try{ return (e && e.stack) ? " | " + String(e.stack).split("\n").slice(0, 3).join(" | ") : ""; }catch(x){ return ""; } }
    function brief(v){
      try{
        if(typeof v === "string") return JSON.stringify(v.length > 60 ? v.slice(0, 60) + "..." : v);
        if(v instanceof Map) return "Map(" + Array.from(v.keys()).join("|") + ")";
        if(Array.isArray(v)) return "Array[" + v.length + "]";
        if(v && typeof v === "object") return (v.constructor && v.constructor.name) || "object";
        return String(v);
      }catch(e){ return "?"; }
    }
    // errors hidden by Promise.allSettled are the usual place app startup dies silently
    if(G.Promise && typeof Promise.allSettled === "function"){
      var orig = Promise.allSettled, n = 0;
      Promise.allSettled = function(list){
        return orig.call(this, list).then(function(rs){
          rs.forEach(function(r, i){ if(r.status === "rejected" && n++ < 25) log("allSettled[" + i + "/" + rs.length + "] rejected: " + brief(r.reason) + " " + String(r.reason) + stk(r.reason)); });
          return rs;
        });
      };
    }
    var TRACED = {
      "router-slot": ["add", "render", "renderPath", "getRouteMatch", "clearChildren", "queryParentRouterSlot"],
      "app-root": ["firstUpdated", "updated", "startup", "setupView", "setupPolyfills", "setupRouter", "setupTopnav", "setupAppServicesDependents", "setupLocalizationManager"]
    };
    G.__lb_trace_cls = function(name, ctor){
      var ms = TRACED[name]; if(!ms) return;
      ms.forEach(function(m){
        var f = ctor.prototype[m]; if(typeof f !== "function") return;
        ctor.prototype[m] = function(){
          var a = Array.prototype.map.call(arguments, brief).join(","), t0 = Date.now(), r;
          log(name + "." + m + "(" + a + ")");
          try{ r = f.apply(this, arguments); }catch(e){ log(name + "." + m + " THREW " + e + stk(e)); throw e; }
          if(r && typeof r.then === "function") r.then(function(v){ log(name + "." + m + " resolved " + brief(v) + " +" + (Date.now() - t0) + "ms"); }, function(e){ log(name + "." + m + " REJECTED " + e + stk(e)); });
          else if(r !== undefined) log(name + "." + m + " -> " + brief(r));
          return r;
        };
      });
    };
    ["navigationstart", "navigationend", "navigationcancel", "navigationsuccess", "navigationerror", "changestate", "pushstate", "replacestate", "popstate", "willchangestate"].forEach(function(n){
      G.addEventListener(n, function(e){ var d = e && e.detail; log("event " + n + (d && d.match && d.match.route ? " route=" + d.match.route.path : "")); });
    });
    var H = G.history;
    if(H) ["pushState", "replaceState", "back", "forward", "go"].forEach(function(m){
      var f = H[m]; if(typeof f !== "function") return;
      H[m] = function(){ log("history." + m + "(" + Array.prototype.map.call(arguments, brief).join(",") + ")"); return f.apply(this, arguments); };
    });
  })();

  // ---- diagnostics for device logs: what did the page build, and what is in it?
  function G_loc(){ try{ return globalThis.location.pathname + globalThis.location.search; }catch(e){ return "?"; } }
  globalThis.__lb_diag = function(){
    var out = [], n = 0, cust = 0, upg = 0, undef = {}, shadows = 0, styleN = 0, styleB = 0, links = 0, inputs = 0, text = [], tl = 0, conn = 0, stack = [[0, false]], g = 0;
    while(stack.length && g++ < 120000){
      var it = stack.pop(), k = it[0], sk = it[1], q = EL[k]; if(!q) continue;
      if(q.tag === "#text"){ if(!sk){ var t = String(q._own || "").replace(/\s+/g, " ").trim(); if(t && tl < 700){ text.push(t); tl += t.length + 1; } } continue; }
      if(q.tag === "#comment") continue;
      if(q.tag !== "#frag" && q.tag !== "#shadow") n++;
      if(q.tag.charAt(0) !== "#" && q.tag.indexOf("-") > 0){ cust++; if(q._up){ upg++; if(lbConnected(k)) conn++; } else undef[q.tag] = (undef[q.tag] || 0) + 1; }
      if(q.tag === "style"){ styleN++; styleB += computeText(k, 0).length; }
      if(q.tag === "a" && q.attrs.href) links++;
      if(q.tag === "input" || q.tag === "textarea" || q.tag === "select") inputs++;
      var sk2 = sk || q.tag === "style" || q.tag === "script" || q.tag === "template";
      var kk = q.kids || []; for(var z = kk.length - 1; z >= 0; z--) stack.push([kk[z], sk2]);
      if(q._shadow >= 0){ shadows++; var sh = EL[q._shadow].kids || []; for(z = sh.length - 1; z >= 0; z--) stack.push([sh[z], sk2]); }
    }
    var un = Object.keys(undef).sort(function(a, b){ return undef[b] - undef[a]; }).slice(0, 12).map(function(x){ return x + "x" + undef[x]; }).join(",");
    out.push("dom: elements=" + n + " customEls=" + cust + " upgraded=" + upg + " connected=" + conn + " shadowRoots=" + shadows + " styleTags=" + styleN + "/" + Math.round(styleB / 1024) + "KB links=" + links + " inputs=" + inputs + " definedTags=" + Object.keys(CE.defs).length);
    out.push("build: js-compat-v5 (modules, web components, router tracing)");
    out.push("dom: never-defined custom tags: " + (un || "none"));
    lbEachEl(0, function(k, q){
      var w = q._w;
      if(q.tag === "router-slot" && q._up && w) out.push("router: router-slot connected=" + lbConnected(k) + " isRoot=" + w.isRoot + " routes=" + (w._routes ? w._routes.length : "?") + " match=" + (w._routeMatch && w._routeMatch.route ? w._routeMatch.route.path : "none") + " lightChildren=" + (q.kids || []).length);
      if(q.tag === "app-root" && q._up && w){ var rs = null; try{ rs = w.routerSlot; }catch(e){ rs = "threw " + e; } out.push("router: app-root hasUpdated=" + w.hasUpdated + " routerSlot=" + (rs === null ? "null" : (typeof rs === "string" ? rs : "found")) + " localeLoading=" + w.localeLoading + " location=" + (G_loc())); }
    });
    out.push("dom: defined: " + Object.keys(CE.defs).slice(0, 70).join(" "));
    out.push("text: " + text.join(" | ").slice(0, 700));
    var ol = [];
    function walk(k, d, ind){
      if(ol.length >= 150 || d > 9) return;
      var q = EL[k]; if(!q) return; var t = q.tag;
      if(t.charAt(0) === "#" && t !== "#shadow") return; if(t === "style" || t === "script" || t === "template") return;
      var kids = (q.kids || []).filter(function(c){ var e = EL[c]; return e && e.tag.charAt(0) !== "#" && e.tag !== "style" && e.tag !== "script"; });
      var sr = q._shadow >= 0 ? EL[q._shadow] : null;
      var st = q.attrs && q.attrs.style ? q.attrs.style : "";
      ol.push(ind + t + (q.attrs && q.attrs.id ? "#" + q.attrs.id : "") + (q.attrs && q.attrs["class"] ? "." + String(q.attrs["class"]).split(/\s+/)[0] : "") + (q.attrs && q.attrs.hidden !== undefined ? " [hidden]" : "") + (/display\s*:\s*none/.test(st) ? " [display:none]" : "") + (sr ? " {shadow}" : "") + " (" + kids.length + ")");
      if(sr) (sr.kids || []).forEach(function(c){ walk(c, d + 1, ind + "  ~"); });
      kids.forEach(function(c){ walk(c, d + 1, ind + "  "); });
    }
    walk(0, 0, "");
    ol.forEach(function(l){ out.push("tree| " + l); });
    return out.join("\n");
  };
})();
)LBJS";
static void lb_reject_tracker(JSContext* ctx, JSValueConst promise, JSValueConst reason, bool is_handled, void* opaque) {
    JsPage* p = (JsPage*)opaque; if (!p) return;
    void* key = JS_VALUE_GET_PTR(promise);
    if (is_handled) { for (auto it = p->rejected.begin(); it != p->rejected.end(); ++it) if (it->first == key) { p->rejected.erase(it); break; } return; }
    if (p->rejected.size() >= 30) return;
    string t = js_str(ctx, reason);
    if (JS_IsObject(reason)) {
        JSValue st = JS_GetPropertyStr(ctx, reason, "stack");
        if (JS_IsString(st)) { string sk = js_str(ctx, st); size_t pos = 0; int n = 0; while (pos < sk.size() && n < 3) { size_t nl = sk.find('\n', pos); string ln = sk.substr(pos, nl == string::npos ? string::npos : nl - pos); if (!ln.empty()) { t += " | " + ln; n++; } if (nl == string::npos) break; pos = nl + 1; } }
        JS_FreeValue(ctx, st);
    }
    p->rejected.push_back({key, t});
}
static void js_report_rejections(JsPage* p) {
    std::set<string> seen;
    for (auto& r : p->rejected) if (seen.insert(r.second).second) { js_append_log(p, "error: unhandled rejection: " + r.second); p->errors++; }
    p->rejected.clear();
}
static bool js_drain_jobs(JsPage* p) {
    if (!p || !p->ctx) return false;
    JSRuntime* rt = JS_GetRuntime(p->ctx);
    if (!rt) return false;
    bool ran = false;
    int guard = 0;
    while (guard++ < 1000) {
        JSContext* job_ctx = nullptr;
        int r = JS_ExecutePendingJob(rt, &job_ctx);
        if (r > 0) { ran = true; continue; }
        if (r < 0) {
            JSContext* c = job_ctx ? job_ctx : p->ctx;
            JSValue exc = JS_GetException(c);
            js_append_log(p, "error: promise: " + js_str(c, exc));
            JS_FreeValue(c, exc);
            p->errors++;
        }
        break;
    }
    js_report_rejections(p);
    return ran;
}
static bool js_eval(JsPage* p, const string& code, const string& name) {
    JSValue v = JS_Eval(p->ctx, code.c_str(), code.size(), name.c_str(), JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(v)) { js_report(p, name); JS_FreeValue(p->ctx, v); return false; }
    JS_FreeValue(p->ctx, v);
    js_drain_jobs(p);
    return true;
}
static void js_dispatch(JsPage* p, const char* type) {
    JSValue g = JS_GetGlobalObject(p->ctx);
    JSValue f = JS_GetPropertyStr(p->ctx, g, "__lb_dispatch");
    if (JS_IsFunction(p->ctx, f)) {
        JSValue a = JS_NewString(p->ctx, type);
        JSValue r = JS_Call(p->ctx, f, JS_UNDEFINED, 1, &a);
        JS_FreeValue(p->ctx, a);
        if (JS_IsException(r)) js_report(p, type);
        JS_FreeValue(p->ctx, r);
    }
    JS_FreeValue(p->ctx, f);
    JS_FreeValue(p->ctx, g);
    js_drain_jobs(p);
}
static void js_pump(JsPage* p) {
    long long end = std::min(now_ms() + 3000, p->deadline ? p->deadline : now_ms() + 3000);
    int calls = 0;
    js_drain_jobs(p);
    while (!p->timers.empty() && calls < 200) {
        if (js_deadline_hit(p) || now_ms() >= end) break;
        size_t best = 0;
        for (size_t i = 1; i < p->timers.size(); i++) if (p->timers[i].due < p->timers[best].due) best = i;
        long long now = now_ms();
        if (p->timers[best].due > now) { usleep(5000); continue; }
        JsTimer t = p->timers[best];
        if (t.every > 0) {
            p->timers[best].due = now + t.every;
            JSValue r = JS_Call(p->ctx, t.cb, JS_UNDEFINED, 0, nullptr);
            if (JS_IsException(r)) js_report(p, "timer");
            JS_FreeValue(p->ctx, r);
            js_drain_jobs(p);
        } else {
            JSValue cb = t.cb;
            p->timers.erase(p->timers.begin() + (long)best);
            JSValue r = JS_Call(p->ctx, cb, JS_UNDEFINED, 0, nullptr);
            JS_FreeValue(p->ctx, cb);
            if (JS_IsException(r)) js_report(p, "timer");
            JS_FreeValue(p->ctx, r);
            js_drain_jobs(p);
        }
        calls++;
    }
}
static string lb_hash_key(const string& area, const string& url) {
    string origin = url;
    size_t pp = url.find("://");
    if (pp != string::npos) { size_t slash = url.find('/', pp + 3); origin = slash == string::npos ? url : url.substr(0, slash); }
    size_t h = 5381; string k = area + "|" + origin;
    for (unsigned char c : k) h = h * 33 + c;
    char buf[32]; snprintf(buf, sizeof buf, "%08x", (unsigned)h);
    return string(buf);
}
static string lb_read_file(const string& path) {
    FILE* f = fopen(path.c_str(), "rb"); if (!f) return "";
    string o; char buf[4096]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) o.append(buf, n);
    fclose(f); return o;
}
static bool lb_write_file(const string& path, const string& data) {
    FILE* f = fopen(path.c_str(), "wb"); if (!f) return false;
    fwrite(data.data(), 1, data.size(), f); fclose(f); return true;
}
// Synchronous HTTP for fetch()/XHR. Returns a JSON string: {status,url,ctype,body}.
// NOTE: this blocks the calling thread (worker on load, main thread on click/timer) for up to ~20s.
static JSValue js_http(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    JsPage* pg = (JsPage*)JS_GetContextOpaque(ctx);
    string method = argc > 0 ? js_str(ctx, argv[0]) : "GET";
    string url = argc > 1 ? js_str(ctx, argv[1]) : "";
    string body = argc > 2 ? js_str(ctx, argv[2]) : "";
    string ct = argc > 3 ? js_str(ctx, argv[3]) : "";
    string accept = argc > 4 ? js_str(ctx, argv[4]) : "";
    long long saved_deadline = pg ? pg->deadline : 0;
    if (pg) pg->deadline = 0;   // the interrupt deadline must not abort the script right after a slow fetch
    string out, final_url, ctype, err; long status = 0;
    const string* postp = body.empty() ? nullptr : &body;
    const string* ctp = ct.empty() ? nullptr : &ct;
    const size_t kBodyCap = 1024u * 1024;
    long long t_http = now_ms();
    http_get(url, out, &final_url, &ctype, kBodyCap, 20, pg ? pg->gen : 0, &err, postp, ctp, &status, accept.empty() ? nullptr : accept.c_str());
    LOG("[js] http %s %.150s -> %ld (%zu bytes, %lld ms)%s%s", method.c_str(), url.c_str(), status, out.size(), now_ms() - t_http, out.size() >= kBodyCap ? " TRUNCATED" : "", err.empty() ? "" : (" " + err).c_str());
    if (pg && saved_deadline) pg->deadline = now_ms() + 5000;
    string j = "{\"status\":" + std::to_string(status) + ",\"url\":" + js_quote(final_url) +
               ",\"ctype\":" + js_quote(ctype) + ",\"body\":" + js_quote(out) + "}";
    return JS_NewString(ctx, j.c_str());
}
static JSValue js_storage_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    string area = argc > 0 ? js_str(ctx, argv[0]) : "local";
    string url = argc > 1 ? js_str(ctx, argv[1]) : "";
    return JS_NewString(ctx, lb_read_file(g_dir + "/jsstore-" + lb_hash_key(area, url) + ".dat").c_str());
}
static JSValue js_storage_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    string area = argc > 0 ? js_str(ctx, argv[0]) : "local";
    string url = argc > 1 ? js_str(ctx, argv[1]) : "";
    string data = argc > 2 ? js_str(ctx, argv[2]) : "";
    lb_write_file(g_dir + "/jsstore-" + lb_hash_key(area, url) + ".dat", data);
    return JS_UNDEFINED;
}
static JSValue js_cookie_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    string host = argc ? js_str(ctx, argv[0]) : "";
    string data = lb_read_file(g_cookie_path);
    string out; size_t pos = 0;
    while (pos <= data.size()) {
        size_t eol = data.find('\n', pos); if (eol == string::npos) eol = data.size();
        string line = data.substr(pos, eol - pos); pos = eol + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') { if (eol >= data.size()) break; continue; }
        vector<string> f; size_t fp = 0;
        while (true) { size_t tab = line.find('\t', fp); if (tab == string::npos) { f.push_back(line.substr(fp)); break; } f.push_back(line.substr(fp, tab - fp)); fp = tab + 1; }
        if (f.size() >= 7) {
            string dom = f[0]; if (!dom.empty() && dom[0] == '.') dom = dom.substr(1);
            bool match = host == dom || (host.size() > dom.size() && host.compare(host.size() - dom.size(), dom.size(), dom) == 0);
            if (match) { if (!out.empty()) out += "; "; out += f[5] + "=" + f[6]; }
        }
        if (eol >= data.size()) break;
    }
    return JS_NewString(ctx, out.c_str());
}
static JSValue js_cookie_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2) return JS_UNDEFINED;
    string host = js_str(ctx, argv[0]);
    string pair = js_str(ctx, argv[1]);
    size_t semi = pair.find(';');
    string nv = semi == string::npos ? pair : pair.substr(0, semi);
    size_t b = nv.find_first_not_of(" \t");
    if (b == string::npos || host.empty()) return JS_UNDEFINED;
    size_t e = nv.find_last_not_of(" \t");
    nv = nv.substr(b, e - b + 1);
    size_t eq = nv.find('=');
    string name = eq == string::npos ? nv : nv.substr(0, eq);
    string value = eq == string::npos ? "" : nv.substr(eq + 1);
    if (name.empty()) return JS_UNDEFINED;
    string data = lb_read_file(g_cookie_path);
    string out; bool replaced = false; size_t pos = 0;
    while (pos <= data.size()) {
        size_t eol = data.find('\n', pos); if (eol == string::npos) eol = data.size();
        string line = data.substr(pos, eol - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        pos = eol + 1;
        if (line.empty()) continue;
        vector<string> f; size_t fp = 0;
        while (true) { size_t tab = line.find('\t', fp); if (tab == string::npos) { f.push_back(line.substr(fp)); break; } f.push_back(line.substr(fp, tab - fp)); fp = tab + 1; }
        bool same = f.size() >= 6 && f[5] == name;
        if (same) { string dom = f[0]; if (!dom.empty() && dom[0] == '.') dom = dom.substr(1); same = (dom == host); }
        if (same && !replaced) { out += host + "\tTRUE\t/\tFALSE\t4102444800\t" + name + "\t" + value + "\n"; replaced = true; }
        else out += line + "\n";
        if (eol >= data.size()) break;
    }
    if (!replaced) out += host + "\tTRUE\t/\tFALSE\t4102444800\t" + name + "\t" + value + "\n";
    if (g_curl && g_cookies_on) { string cl = host + "\tTRUE\t/\tFALSE\t4102444800\t" + name + "\t" + value; curl_easy_setopt(g_curl, CURLOPT_COOKIELIST, cl.c_str()); }
    lb_write_file(g_cookie_path, out);
    return JS_UNDEFINED;
}
static void js_push_rects(JsPage* p, const vector<std::pair<int, Rect>>& rects, int scroll_y, int viewport_h);

// ---- ES modules (Phase 5) -------------------------------------------------------------------------------
// QuickJS resolves and loads every static import synchronously while a module is compiled, and import() falls
// back to the same loader, so one normalizer + one loader cover both. Modules are fetched with http_get on
// whatever thread runs the script. Network time is added back onto the page's CPU deadline so a long chain of
// small modules is not killed for being slow to download.
static const char* JS_IMPORTMAP_JS = R"LBJS(
(function(){
  var M = { imports:{}, scopes:{} };
  function lookup(tbl, spec){
    if(!tbl) return null;
    if(typeof tbl[spec]==="string") return tbl[spec];
    var best=null;
    for(var k in tbl){ if(k.charAt(k.length-1)==="/" && spec.indexOf(k)===0 && typeof tbl[k]==="string" && (best===null || k.length>best.length)) best=k; }
    return best===null ? null : tbl[best] + spec.substring(best.length);
  }
  globalThis.__lb_addmap = function(txt){
    try{
      var m = JSON.parse(txt);
      if(m.imports) for(var k in m.imports) if(!(k in M.imports)) M.imports[k]=m.imports[k];
      if(m.scopes) for(var s in m.scopes){ var t=M.scopes[s]||(M.scopes[s]={}); for(var k2 in m.scopes[s]) t[k2]=m.scopes[s][k2]; }
    }catch(e){ globalThis.console.error("importmap: "+e); }
  };
  globalThis.__lb_cur = function(has, src){
    var se = document.querySelector("script");
    if(se){ if(has && src) se.setAttribute("src", src); else se.removeAttribute("src"); document.currentScript = has ? se : null; return; }
    document.currentScript = has ? {src:src, tagName:"SCRIPT", nodeName:"SCRIPT", nodeType:1, type:"", async:false, defer:false, dataset:{}, attributes:[], parentNode:null, parentElement:null, ownerDocument:document,
      getAttribute:function(n){ return (n === "src" && src) ? src : null; }, hasAttribute:function(n){ return n === "src" && !!src; }} : null;
  };
  globalThis.__lb_resolve = function(spec, base){
    var path = base.replace(/^[a-zA-Z][a-zA-Z0-9+.-]*:\/\/[^\/]*/, "");
    var best=null;
    for(var s in M.scopes){ if((base.indexOf(s)===0 || (s.charAt(0)==="/" && path.indexOf(s)===0)) && (best===null || s.length>best.length)) best=s; }
    var r = best!==null ? lookup(M.scopes[best], spec) : null;
    return r!==null ? r : lookup(M.imports, spec);
  };
})();
)LBJS";
static string lb_map_lookup(JsPage* p, const string& spec, const string& base) {
    JSContext* ctx = p->ctx; string out;
    JSValue g = JS_GetGlobalObject(ctx), f = JS_GetPropertyStr(ctx, g, "__lb_resolve");
    if (JS_IsFunction(ctx, f)) {
        JSValue a[2] = { JS_NewString(ctx, spec.c_str()), JS_NewString(ctx, base.c_str()) };
        JSValue r = JS_Call(ctx, f, JS_UNDEFINED, 2, a);
        JS_FreeValue(ctx, a[0]); JS_FreeValue(ctx, a[1]);
        if (JS_IsString(r)) out = js_str(ctx, r);
        else if (JS_IsException(r)) JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, f); JS_FreeValue(ctx, g);
    return out;
}
static bool lb_url_like(const string& s) {
    if (s.rfind("/", 0) == 0 || s.rfind("./", 0) == 0 || s.rfind("../", 0) == 0) return true;
    size_t c = s.find(':');
    if (c == string::npos || c == 0) return false;
    for (size_t i = 0; i < c; i++) if (!isalnum((unsigned char)s[i]) && s[i] != '+' && s[i] != '-' && s[i] != '.') return false;
    return true;
}
static char* lb_mod_normalize(JSContext* ctx, const char* base_c, const char* name_c, void* opaque) {
    JsPage* p = (JsPage*)opaque;
    string base = base_c ? base_c : "", spec = name_c ? name_c : "";
    size_t h = base.find('#'); if (h != string::npos) base.resize(h);
    if (base.rfind("http://", 0) != 0 && base.rfind("https://", 0) != 0) { base = p->url; h = base.find('#'); if (h != string::npos) base.resize(h); }
    string out, mapped = lb_map_lookup(p, spec, base);
    if (!mapped.empty()) out = resolve_url(p->url, mapped);
    else if (lb_url_like(spec)) {
        out = resolve_url(base, spec);
        string m2 = lb_map_lookup(p, out, base);
        if (!m2.empty()) out = resolve_url(p->url, m2);
    } else { JS_ThrowTypeError(ctx, "cannot resolve bare module specifier '%s' (no import map entry)", spec.c_str()); return nullptr; }
    if (out.rfind("http://", 0) != 0 && out.rfind("https://", 0) != 0) { JS_ThrowTypeError(ctx, "unsupported module address '%s'", out.c_str()); return nullptr; }
    return js_strdup(ctx, out.c_str());
}
static void lb_set_meta(JSContext* ctx, JSModuleDef* m, const string& url) {
    JSValue meta = JS_GetImportMeta(ctx, m);
    if (JS_IsObject(meta)) { string u = url; size_t h = u.find("#module-"); if (h != string::npos) u.resize(h); JS_DefinePropertyValueStr(ctx, meta, "url", JS_NewString(ctx, u.c_str()), JS_PROP_C_W_E); }
    JS_FreeValue(ctx, meta);
}
static JSModuleDef* lb_mod_load(JSContext* ctx, const char* name, void* opaque) {
    JsPage* p = (JsPage*)opaque;
    string url = name;
    if (p->gen && g_gen.load() != p->gen) { JS_ThrowReferenceError(ctx, "module load cancelled (page changed): %s", name); return nullptr; }
    if (p->mod_count >= 300 || p->mod_bytes > 8u * 1024 * 1024) { JS_ThrowReferenceError(ctx, "too many/large modules, not loading %s", name); return nullptr; }
    string body, err; long status = 0;
    long long t0 = now_ms();
    bool ok = http_get(url, body, nullptr, nullptr, 2u * 1024 * 1024, 10, p->gen, &err, nullptr, nullptr, &status);
    if (p->deadline) p->deadline += now_ms() - t0;   // download time is not script CPU time
    if (!ok || status >= 400 || body.empty()) { JS_ThrowReferenceError(ctx, "could not load module %s (%s)", name, status ? ("HTTP " + std::to_string(status)).c_str() : (err.empty() ? "network error" : err.c_str())); return nullptr; }
    p->mod_count++; p->mod_bytes += body.size();
    LOG("[js] module %s (%zu bytes)", url.c_str(), body.size());
    JSValue fv = JS_Eval(ctx, body.c_str(), body.size(), url.c_str(), JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(fv)) return nullptr;
    JSModuleDef* m = (JSModuleDef*)JS_VALUE_GET_PTR(fv);
    lb_set_meta(ctx, m, url);
    JS_FreeValue(ctx, fv);
    return m;
}
static bool js_eval_module(JsPage* p, const string& code, const string& name) {
    JSContext* ctx = p->ctx;
    JSValue fv = JS_Eval(ctx, code.c_str(), code.size(), name.c_str(), JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(fv)) { js_report(p, name); return false; }
    if (JS_VALUE_GET_TAG(fv) == JS_TAG_MODULE) lb_set_meta(ctx, (JSModuleDef*)JS_VALUE_GET_PTR(fv), name);
    JSValue r = JS_EvalFunction(ctx, fv);   // takes fv; for a module this returns a promise
    bool ok = true;
    if (JS_IsException(r)) { js_report(p, name); ok = false; }
    else {
        js_drain_jobs(p);
        if (JS_IsObject(r) && JS_PromiseState(ctx, r) == JS_PROMISE_REJECTED) {
            JSValue e = JS_PromiseResult(ctx, r);
            js_append_log(p, "error: " + name + ": " + js_str(ctx, e));
            JS_FreeValue(ctx, e); p->errors++; ok = false;
        }
    }
    JS_FreeValue(ctx, r);
    return ok;
}
static void run_page_scripts(const vector<JsScript>& scripts, litehtml::document::ptr doc, const string& url, const string& title, int pw, int ph, int gen, int& errors_out, string& log_out, string& nav_out, string& html_out, string& title_out, JsPage** page_out) {
    JsPage* page_ptr = new JsPage;
    JsPage& page = *page_ptr; page.gen = gen;
    long long page_deadline = g_deadline_ms.load();
    page.deadline = page_deadline ? std::min(page_deadline, now_ms() + 5000) : now_ms() + 5000;
    page.rt = JS_NewRuntime();
    if (!page.rt) { errors_out = 1; log_out = "error: could not create JS runtime"; delete page_ptr; return; }
    JS_SetMemoryLimit(page.rt, 160u * 1024 * 1024);
    JS_SetHostPromiseRejectionTracker(page.rt, lb_reject_tracker, &page);
    JS_SetMaxStackSize(page.rt, 4 * 1024 * 1024);
    JS_SetInterruptHandler(page.rt, js_interrupt, &page);
    page.ctx = JS_NewContext(page.rt);
    if (!page.ctx) { JS_FreeRuntime(page.rt); errors_out = 1; log_out = "error: could not create JS context"; delete page_ptr; return; }
    JS_SetContextOpaque(page.ctx, &page);
    page.url = url;
    if (!g_js_page_styles.empty()) {
        string arr = "globalThis.__LB_PAGE_STYLES=[";
        for (size_t i = 0; i < g_js_page_styles.size(); i++) { if (i) arr += ","; arr += js_quote(g_js_page_styles[i]); }
        arr += "];";
        js_eval(&page, arr, "page-styles");
    }
    JS_SetModuleLoaderFunc(page.rt, lb_mod_normalize, lb_mod_load, &page);
    JSValue global = JS_GetGlobalObject(page.ctx);
    JSValue console_obj = JS_NewObject(page.ctx);
    static const JSCFunctionListEntry console_funcs[] = {
        JS_CFUNC_DEF("log", 0, js_console_log),
        JS_CFUNC_DEF("info", 0, js_console_info),
        JS_CFUNC_DEF("warn", 0, js_console_warn),
        JS_CFUNC_DEF("error", 0, js_console_error),
    };
    JS_SetPropertyFunctionList(page.ctx, console_obj, console_funcs, 4);
    JS_SetPropertyStr(page.ctx, global, "console", console_obj);
    static const JSCFunctionListEntry timer_funcs[] = {
        JS_CFUNC_DEF("__lb_set_timeout", 2, js_set_timeout),
        JS_CFUNC_DEF("__lb_set_interval", 2, js_set_interval),
        JS_CFUNC_DEF("__lb_clear_timer", 1, js_clear_timer),
        JS_CFUNC_DEF("__lb_http", 5, js_http),
        JS_CFUNC_DEF("__lb_storage_get", 2, js_storage_get),
        JS_CFUNC_DEF("__lb_storage_set", 3, js_storage_set),
        JS_CFUNC_DEF("__lb_cookie_get", 1, js_cookie_get),
        JS_CFUNC_DEF("__lb_cookie_set", 2, js_cookie_set),
    };
    JS_SetPropertyFunctionList(page.ctx, global, timer_funcs, 8);
    JS_SetPropertyStr(page.ctx, global, "__LB_URL__", JS_NewString(page.ctx, url.c_str()));
    JS_SetPropertyStr(page.ctx, global, "__LB_TITLE__", JS_NewString(page.ctx, title.c_str()));
    JS_SetPropertyStr(page.ctx, global, "__LB_UA__", JS_NewString(page.ctx, g_ua.c_str()));
    JS_SetPropertyStr(page.ctx, global, "__LB_W__", JS_NewInt32(page.ctx, pw));
    JS_SetPropertyStr(page.ctx, global, "__LB_H__", JS_NewInt32(page.ctx, ph));
    JS_SetPropertyStr(page.ctx, global, "__LB_NAV__", JS_NewString(page.ctx, ""));
    JS_FreeValue(page.ctx, global);
    js_eval(&page, js_elements_js(doc) + string(JS_BOOTSTRAP), "litebrowser-bootstrap");
    {
        vector<std::pair<int, Rect>> lb_init_rects;
        int lb_n = 0;
        std::function<void(const litehtml::element::ptr&)> lb_rw = [&](const litehtml::element::ptr& e) {
            if (!e) return;
            int my_idx = lb_n++;
            if (my_idx < 2000) {
                try { auto pp = e->get_placement(); if (pp.width > 0 && pp.height > 0) lb_init_rects.push_back({my_idx, Rect{pp.x, pp.y, pp.width, pp.height}}); } catch (...) {}
            }
            for (auto& c : e->children()) lb_rw(c);
        };
        if (doc && doc->root()) lb_rw(doc->root());
        js_push_rects(&page, lb_init_rects, 0, ph);
    }
    js_eval(&page, JS_IMPORTMAP_JS, "importmap-helper");
    for (auto& s : scripts) if (s.kind == 2) { string q = "globalThis.__lb_addmap(" + js_quote(s.code) + ");"; js_eval(&page, q, s.name); }
    for (auto& s : scripts) {          // classic scripts run in document order, as the parser reaches them
        if (js_deadline_hit(&page)) break;
        if (s.kind == 0) {
            bool is_src = s.name.rfind("http://", 0) == 0 || s.name.rfind("https://", 0) == 0;
            js_eval(&page, "globalThis.__lb_cur(true," + js_quote(is_src ? s.name : string()) + ");", "currentScript");
            js_eval(&page, s.code, s.name);
            js_eval(&page, "globalThis.__lb_cur(false);", "currentScript");
        }
    }
    for (auto& s : scripts) {          // modules are deferred: they run after parsing, in order, before DOMContentLoaded
        if (js_deadline_hit(&page)) break;
        if (s.kind == 1) js_eval_module(&page, s.code, s.name);
    }
    js_dispatch(&page, "DOMContentLoaded");
    js_dispatch(&page, "load");
    js_pump(&page);
    {   // a census of what the page built, into the log (about:jslog and the launcher log)
        JSValue g0 = JS_GetGlobalObject(page.ctx);
        JSValue f0 = JS_GetPropertyStr(page.ctx, g0, "__lb_diag");
        if (JS_IsFunction(page.ctx, f0)) {
            JSValue r0 = JS_Call(page.ctx, f0, JS_UNDEFINED, 0, nullptr);
            if (!JS_IsException(r0)) {
                string dg = js_str(page.ctx, r0); size_t pos = 0;
                while (pos < dg.size()) { size_t nl = dg.find('\n', pos); string ln = dg.substr(pos, nl == string::npos ? string::npos : nl - pos); LOG("[js] %s", ln.c_str()); if (nl == string::npos) break; pos = nl + 1; }
            } else js_report(&page, "diag");
            JS_FreeValue(page.ctx, r0);
        }
        JS_FreeValue(page.ctx, f0); JS_FreeValue(page.ctx, g0);
    }
    {
        JSValue g = JS_GetGlobalObject(page.ctx);
        JSValue d = JS_GetPropertyStr(page.ctx, g, "__LB_DIRTY__");
        bool dirty = js_str(page.ctx, d) == "1";
        JS_FreeValue(page.ctx, d);
        if (dirty) {
            JSValue f = JS_GetPropertyStr(page.ctx, g, "__lb_serialize");
            if (JS_IsFunction(page.ctx, f)) {
                long long t_ser = now_ms();
                LOG("[js] serializing the DOM...");
                JSValue r = JS_Call(page.ctx, f, JS_UNDEFINED, 0, nullptr);
                if (!JS_IsException(r)) { html_out = js_str(page.ctx, r); LOG("[js] serialized DOM: %zu bytes in %lld ms", html_out.size(), now_ms() - t_ser); if (!html_out.empty()) lb_write_file(g_dir + "/last_js_dom.html", html_out); }
                else js_report(&page, "serialize");
                JS_FreeValue(page.ctx, r);
            }
            JS_FreeValue(page.ctx, f);
            JSValue t = JS_GetPropertyStr(page.ctx, g, "__LB_TIT__");
            title_out = js_str(page.ctx, t);
            JS_FreeValue(page.ctx, t);
        }
        JS_FreeValue(page.ctx, g);
    }
    {
        JSValue g = JS_GetGlobalObject(page.ctx);
        JSValue n = JS_GetPropertyStr(page.ctx, g, "__LB_NAV__");
        if (!JS_IsUndefined(n) && !JS_IsNull(n)) nav_out = js_str(page.ctx, n);
        JS_FreeValue(page.ctx, n);
        JS_FreeValue(page.ctx, g);
    }
    errors_out = page.errors; log_out = page.log;
    if (page_out) { page.deadline = 0; *page_out = page_ptr; return; }   // Phase 4: main thread owns it from here
    for (auto& t : page.timers) JS_FreeValue(page.ctx, t.cb);
    JS_FreeContext(page.ctx);
    JS_FreeRuntime(page.rt);
}
static void js_destroy_page(JsPage* p) {
    if (!p) return;
    if (!p->log.empty()) {
        if (!g_js_log_all.empty()) g_js_log_all += "\n---\n";
        g_js_log_all += p->log;
        if (g_js_log_all.size() > 60000) g_js_log_all = g_js_log_all.substr(g_js_log_all.size() - 60000);
    }
    if (p->ctx) { for (auto& t : p->timers) JS_FreeValue(p->ctx, t.cb); JS_FreeContext(p->ctx); }
    if (p->rt) JS_FreeRuntime(p->rt);
    delete p;
}
static void js_clear_state(JsPage* p) {
    if (!p || !p->ctx) return;
    JSValue g = JS_GetGlobalObject(p->ctx);
    JS_SetPropertyStr(p->ctx, g, "__LB_DIRTY__", JS_NewInt32(p->ctx, 0));
    JS_SetPropertyStr(p->ctx, g, "__LB_NAV__", JS_NewString(p->ctx, ""));
    JS_FreeValue(p->ctx, g);
}
static void js_collect_state(JsPage* p, string& html_out, string& nav_out, string& title_out) {
    html_out.clear(); nav_out.clear(); title_out.clear();
    if (!p || !p->ctx) return;
    JSValue g = JS_GetGlobalObject(p->ctx);
    JSValue d = JS_GetPropertyStr(p->ctx, g, "__LB_DIRTY__");
    bool dirty = js_str(p->ctx, d) == "1";
    JS_FreeValue(p->ctx, d);
    if (dirty) {
        JSValue f = JS_GetPropertyStr(p->ctx, g, "__lb_serialize");
        if (JS_IsFunction(p->ctx, f)) {
            JSValue r = JS_Call(p->ctx, f, JS_UNDEFINED, 0, nullptr);
            if (!JS_IsException(r)) html_out = js_str(p->ctx, r);
            else js_report(p, "serialize");
            JS_FreeValue(p->ctx, r);
        }
        JS_FreeValue(p->ctx, f);
    }
    JSValue n = JS_GetPropertyStr(p->ctx, g, "__LB_NAV__");
    if (!JS_IsUndefined(n) && !JS_IsNull(n)) nav_out = js_str(p->ctx, n);
    JS_FreeValue(p->ctx, n);
    JSValue t = JS_GetPropertyStr(p->ctx, g, "__LB_TIT__");
    title_out = js_str(p->ctx, t);
    JS_FreeValue(p->ctx, t);
    JS_FreeValue(p->ctx, g);
    if (dirty) js_clear_state(p);
}
struct JsClickRes { bool ok = false, handled = false, prevented = false; };
static JsClickRes js_dispatch_click(JsPage* p, int idx) {
    JsClickRes out;
    if (!p || !p->ctx || idx < 0) return out;
    p->deadline = now_ms() + 1000;
    JSValue g = JS_GetGlobalObject(p->ctx);
    JSValue f = JS_GetPropertyStr(p->ctx, g, "__lb_click");
    if (JS_IsFunction(p->ctx, f)) {
        JSValue a = JS_NewInt32(p->ctx, idx);
        JSValue r = JS_Call(p->ctx, f, JS_UNDEFINED, 1, &a);
        JS_FreeValue(p->ctx, a);
        out.ok = true;
        if (JS_IsException(r)) js_report(p, "click");
        else if (!JS_IsUndefined(r) && !JS_IsNull(r)) {
            JSValue h = JS_GetPropertyStr(p->ctx, r, "handled");
            out.handled = js_str(p->ctx, h) == "true";
            JS_FreeValue(p->ctx, h);
            JSValue pv = JS_GetPropertyStr(p->ctx, r, "prevented");
            out.prevented = js_str(p->ctx, pv) == "true";
            JS_FreeValue(p->ctx, pv);
        }
        JS_FreeValue(p->ctx, r);
    }
    JS_FreeValue(p->ctx, f);
    JS_FreeValue(p->ctx, g);
    js_drain_jobs(p);
    p->deadline = 0;
    return out;
}
static JsClickRes js_dispatch_event(JsPage* p, int idx, const string& type, const string& key = "") {
    JsClickRes out;
    if (!p || !p->ctx || idx < 0) return out;
    p->deadline = now_ms() + 1000;
    JSValue g = JS_GetGlobalObject(p->ctx);
    JSValue f = JS_GetPropertyStr(p->ctx, g, "__lb_event");
    if (JS_IsFunction(p->ctx, f)) {
        JSValue a = JS_NewInt32(p->ctx, idx);
        JSValue b = JS_NewString(p->ctx, type.c_str());
        JSValue kk = key.empty() ? JS_UNDEFINED : JS_NewString(p->ctx, key.c_str());
        JSValue args[3] = {a, b, kk};
        JSValue r = JS_Call(p->ctx, f, JS_UNDEFINED, 3, args);
        JS_FreeValue(p->ctx, a); JS_FreeValue(p->ctx, b); JS_FreeValue(p->ctx, kk);
        out.ok = true;
        if (JS_IsException(r)) js_report(p, type);
        else if (!JS_IsUndefined(r) && !JS_IsNull(r)) {
            JSValue h = JS_GetPropertyStr(p->ctx, r, "handled");
            out.handled = js_str(p->ctx, h) == "true";
            JS_FreeValue(p->ctx, h);
            JSValue pv = JS_GetPropertyStr(p->ctx, r, "prevented");
            out.prevented = js_str(p->ctx, pv) == "true";
            JS_FreeValue(p->ctx, pv);
        }
        JS_FreeValue(p->ctx, r);
    }
    JS_FreeValue(p->ctx, f);
    JS_FreeValue(p->ctx, g);
    js_drain_jobs(p);
    p->deadline = 0;
    return out;
}
static void js_push_rects(JsPage* p, const vector<std::pair<int, Rect>>& rects, int scroll_y, int viewport_h) {
    if (!p || !p->ctx) return;
    string code = "globalThis.__lb_setrects&&globalThis.__lb_setrects({";
    for (size_t i = 0; i < rects.size(); i++) {
        if (i) code += ",";
        code += std::to_string(rects[i].first) + ":[" + std::to_string(rects[i].second.x) + "," + std::to_string(rects[i].second.y) + "," +
                std::to_string(rects[i].second.w) + "," + std::to_string(rects[i].second.h) + "]";
    }
    code += "}," + std::to_string(scroll_y) + "," + std::to_string(viewport_h) + ");";
    js_eval(p, code, "rects");
}
static bool js_pump_due(JsPage* p) {
    if (!p || !p->ctx) return false;
    p->deadline = now_ms() + 200;
    bool ran = js_drain_jobs(p);
    int calls = 0;
    while (!p->timers.empty() && calls < 20) {
        if (js_deadline_hit(p)) break;
        size_t best = 0;
        for (size_t i = 1; i < p->timers.size(); i++) if (p->timers[i].due < p->timers[best].due) best = i;
        long long now = now_ms();
        if (p->timers[best].due > now) break;
        JsTimer t = p->timers[best];
        if (t.every > 0) {
            p->timers[best].due = now + t.every;
            JSValue r = JS_Call(p->ctx, t.cb, JS_UNDEFINED, 0, nullptr);
            if (JS_IsException(r)) js_report(p, "timer");
            JS_FreeValue(p->ctx, r);
            if (js_drain_jobs(p)) ran = true;
        } else {
            JSValue cb = t.cb;
            p->timers.erase(p->timers.begin() + (long)best);
            JSValue r = JS_Call(p->ctx, cb, JS_UNDEFINED, 0, nullptr);
            JS_FreeValue(p->ctx, cb);
            if (JS_IsException(r)) js_report(p, "timer");
            JS_FreeValue(p->ctx, r);
            if (js_drain_jobs(p)) ran = true;
        }
        ran = true; calls++;
    }
    p->deadline = 0;
    return ran;
}
static void run_job(const Job& j) {
    g_cont.job_gen = j.gen;
    g_job_gen = j.gen;
    g_job_bytes = 0;
    g_pct = 1;
    g_cont.reset_job_counts();
    g_cont.img_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(j.reuse ? 12 : std::max(10, g_set.timeout_s * 2 / 3));   // a JS re-render must not spend the whole time limit on pictures
    long long t_start = now_ms();
    g_deadline_ms = t_start + (long long)std::max(5, g_set.timeout_s) * 1000;
    struct DeadlineClear { ~DeadlineClear() { g_deadline_ms = 0; } } deadline_clear;
    string html, final_url = j.url, ctype, info;
    vector<JsScript> js_scripts_list; int js_errors = 0; string js_log, js_nav, js_html, js_title; JsPage* js_page = nullptr;
    if (j.reuse) { html = j.html; final_url = j.final_url; }
    else if (j.url == "about:home") { html = home_html(); final_url = "about:home"; }
    else if (j.url == "about:settings") { html = settings_html(); final_url = "about:settings"; }
    else if (j.url == "about:history") { html = history_html(); final_url = "about:history"; }
    else if (j.url == "about:downloads") { html = downloads_html(); final_url = "about:downloads"; }
    else if (j.url == "about:help") { html = help_html(); final_url = "about:help"; }
    else if (j.url == "about:jslog") { html = jslog_html(); final_url = "about:jslog"; }
    else if (j.url == "about:error") { html = j.html; final_url = "about:error"; }
    else {
        set_pct(2); set_status("Connecting...");
        string err, body;
        long status = 0;
        bool vs = j.url.rfind("view-source:", 0) == 0;
        string fetch_url = vs ? j.url.substr(12) : j.url;
        if (!http_get(fetch_url, body, &final_url, &ctype, (size_t)std::max(100, g_set.maxkb) * 1024, 25, j.gen, &err, j.post.body.empty() ? nullptr : &j.post.body, j.post.ct.empty() ? nullptr : &j.post.ct, &status)) {
            if (g_gen.load() != j.gen) return;
            { long long d = g_deadline_ms.load(); if (d && now_ms() > d) throw JobAbort{"time"}; }
            info = status ? "HTTP " + std::to_string(status) : "no response";
            if (!body.empty() && err.rfind("HTTP", 0) == 0 && !vs) {   // show the server's own error page, with a banner
                html = "<div style=\"background:#fde8e8;color:#900;padding:8px;margin:6px;font-family:sans-serif\"><b>" + html_escape(err) +
                       "</b> - the server refused this request. Some sites (Reddit, Cloudflare-protected sites) block small or non-mainstream browsers.</div>" + body;
            } else html = error_page(j.url, err);
        } else if (vs) {
            info = "HTTP " + std::to_string(status) + " (source)";
            html = page_wrap("<p style=\"font-family:sans-serif\"><b>Source of " + html_escape(final_url) + "</b><br>HTTP " + std::to_string(status) +
                             ", " + html_escape(ctype) + ", " + std::to_string(body.size()) + " bytes" + (body.size() > 200000 ? " (showing the first 200000)" : "") +
                             "</p><pre style=\"font-size:13px\">" + html_escape(body.substr(0, 200000)) + "</pre>");
            final_url = "view-source:" + final_url;
        } else {
            info = "HTTP " + std::to_string(status);
            if (tl_truncated) body = "<div style=\"background:#fff3cd;color:#664d03;padding:8px;margin:6px;font-family:sans-serif\">Page cut off at the size limit (" + std::to_string(g_set.maxkb) + " KB). Raise it in Settings to load the rest.</div>" + body;
            string lc = lower(ctype);
            if (lc.rfind("image/", 0) == 0) html = page_wrap("<img src=\"" + html_escape(final_url) + "\">");
            else if (downloadable_ctype(ctype)) html = page_wrap("<h2>Downloadable file</h2><p><b>" + html_escape(filename_from_url(final_url, ctype)) + "</b></p><p><a href=\"about:download?u=" + urlencode(final_url) + "\">Download it</a> &nbsp; <a href=\"about:downloads\">Downloads</a></p>");
            else if (lc.rfind("text/plain", 0) == 0) html = page_wrap("<pre>" + html_escape(body) + "</pre>");
            else if (lc.empty() || lc.find("html") != string::npos || lc.find("xml") != string::npos) {
                string head = lower(body.substr(0, 2048));
                if (lc.find("iso-8859") != string::npos || lc.find("1252") != string::npos || head.find("charset=iso-8859") != string::npos ||
                    head.find("charset=windows-125") != string::npos || head.find("charset=\"iso-8859") != string::npos)
                    body = latin1_to_utf8(body);
                html = body;
            } else html = error_page(final_url, "Can't display content of type " + ctype);
        }
    }
    if (g_gen.load() != j.gen) return;
    if (!j.reuse && final_url.rfind("about:", 0) != 0 && final_url.rfind("view-source:", 0) != 0) {
        size_t before = html.size();
        html = expand_include_fragments(html, final_url, j.gen);
        html = github_repo_banner(html, final_url);
        if (g_set.js) { collect_scripts(html, final_url, j.gen, js_scripts_list); if (g_set.css) js_collect_page_styles(html); else g_js_page_styles.clear(); }
        html = strip_bloat(html);                          // scripts + inline SVG: megabytes the page can't use
        if (g_set.safe_layout) html = defang_layout(html);  // inline <style> / style="" too
        DBG("html %zu -> %zu bytes after clean-up", before, html.size());
        g_cont.css_total = g_set.css ? (int)std::min<size_t>(count_tags(html, "link", "stylesheet"), Container::CSS_MAX_FILES) : 0;
        g_cont.img_total = g_set.images ? (int)std::min<size_t>(count_tags(html, "img"), Container::IMG_MAX) : 0;
    }
    guard_check();
    set_pct(20);
    g_cont.progress_update();
    if (g_cont.css_total + g_cont.img_total == 0) set_status("Reading the page...");
    g_cont.font_px = 16; g_cont.scale = j.scale; g_cont.force_serif = j.book; g_cont.pw = j.pw; g_cont.ph = j.ph;
    g_cont.load_base = final_url; g_cont.load_title.clear();
    string master = master_css_for(j.scale);
    if (!j.reuse && final_url.rfind("about:", 0) != 0 && final_url.rfind("view-source:", 0) != 0) prefetch_css(html, final_url);
    guard_check();
    {   // big or risky pages get a trial layout in a child process first
        size_t lts = (size_t)std::count(html.begin(), html.end(), '<');
        bool heavy = html.size() > 80 * 1024 || g_cont.job_css_bytes > 100 * 1024 || lts > 3000 || !g_set.safe_layout;
        if (heavy && g_set.probe && final_url.rfind("about:", 0) != 0) {
            set_status("Checking that the page is safe to lay out..."); set_pct(82);
            long long left = g_deadline_ms.load() - now_ms();
            int rc = probe_layout(html, master, j.pw, std::max(5LL, left / 1000));
            DBG("probe result %d", rc);
            if (rc == -1) return;
            if (rc == 1) throw JobAbort{"time"};
            if (rc == 2) throw JobAbort{"memory"};
            if (rc == 3) throw JobAbort{"layout"};
        }
    }
    set_status("Laying out the page...");
    set_pct(85);
    auto doc = litehtml::document::createFromString(html.c_str(), &g_cont, master.c_str());
    if (!doc) return;
    guard_check();
    doc->render(j.pw);
    if (g_set.js && !js_scripts_list.empty() && g_gen.load() == j.gen) {
        js_collect_attr_names(html);
        LOG("[js] page inline styles captured: %zu block(s) (css setting %d)", g_js_page_styles.size(), (int)g_set.css);
        run_page_scripts(js_scripts_list, doc, final_url, g_cont.load_title, j.pw, j.ph, j.gen, js_errors, js_log, js_nav, js_html, js_title, &js_page);
    }
    if (!js_html.empty() && js_errors > 0 && js_html.size() * 5 < html.size() * 2) {   // under 40% of what the server sent, with script errors: the scripts broke it, show the page as delivered
        LOG("[js] the scripts left %zu bytes of a %zu byte page and reported %d error(s): keeping the page as delivered", js_html.size(), html.size(), js_errors);
        js_html.clear();
        if (js_page) { js_destroy_page(js_page); js_page = nullptr; }   // and stop its scripts re-rendering the page over the good copy later
    }
    if (!js_html.empty() && g_gen.load() == j.gen) {
        long long t_parse = now_ms();
        LOG("[js] handing %zu bytes to litehtml (parse + style)...", js_html.size());
        auto d2 = litehtml::document::createFromString(js_html.c_str(), &g_cont, master.c_str());
        LOG("[js] litehtml parse+style done in %lld ms, laying out at width %d...", now_ms() - t_parse, j.pw);
        long long t_rend = now_ms();
        if (d2) { d2->render(j.pw); doc = d2; html = js_html; if (!js_title.empty()) g_cont.load_title = js_title; LOG("[js] re-rendered mutated DOM (%zu bytes): parse+style %lld ms, layout %lld ms", js_html.size(), t_rend - t_parse, now_ms() - t_rend); }
    }
    if (!j.title_override.empty()) g_cont.load_title = j.title_override;
    set_pct(95);
    bool empty_page = false;
    {   // blank-page diagnosis: no visible text at all usually means "needs JavaScript" or a block page
        string all; doc->root()->get_text(all);
        size_t vis = 0; for (unsigned char c : all) if (!isspace(c)) vis++;
        empty_page = vis < 12 && j.url.rfind("view-source:", 0) != 0;
    }
    if (empty_page) {
        string note = page_wrap("<h2>This page has no visible content</h2><p>That usually means the site draws everything with JavaScript "
                                "(which this browser can't run) or that it blocked the request.</p><p>" + html_escape(info) +
                                "</p><p><a href=\"view-source:" + html_escape(final_url) + "\">Show the page source</a></p>"
                                "<p>Sites that work best serve plain HTML: try a text/lite version of the site.</p>");
        auto d2 = litehtml::document::createFromString(note.c_str(), &g_cont, master.c_str());
        if (d2) { d2->render(j.pw); doc = d2; }
    }
    if (empty_page && js_page) { js_destroy_page(js_page); js_page = nullptr; }
    Result r;
    r.gen = j.gen; r.doc = doc; r.html = html; r.final_url = final_url; r.title = g_cont.load_title; r.base = g_cont.load_base;
    r.width = doc->width(); r.height = doc->height();
    if (!j.reuse && info.rfind("HTTP", 0) == 0 && info.find("(source)") == string::npos) {
        char tb[48]; snprintf(tb, sizeof tb, " - %.1f s", (now_ms() - t_start) / 1000.0);
        info += " - " + fmt_bytes(g_job_bytes.load()) + " transferred" + tb;
        if (g_cont.css_skipped > 0) info += " - " + std::to_string(g_cont.css_skipped) + " stylesheets skipped (style budget)";
    }
    r.info = info; r.reuse = j.reuse;
    if (empty_page) r.info += (r.info.empty() ? "" : " - ") + string("page is empty");
    r.js_scripts = (int)js_scripts_list.size(); r.js_errors = js_errors; r.js_log = js_log; r.js_nav = js_nav;
    r.js_page = js_page;
    if (!js_scripts_list.empty()) r.info += string(r.info.empty() ? " - " : " - ") + "JS: " + std::to_string(js_scripts_list.size()) + " script(s), " + std::to_string(js_errors) + " error(s)";
    if (!js_html.empty()) r.info += " - JS mutated DOM";
    if (!js_nav.empty()) r.info += " - JS wanted: " + js_nav.substr(0, 80);    
    try {
        std::unordered_map<litehtml::element*, int> js_index_of;
        if (g_set.js && doc && doc->root()) {
            int js_walk_n = 0;
            std::function<void(const litehtml::element::ptr&)> js_walk;
            js_walk = [&](const litehtml::element::ptr& e) {
                if (!e) return;
                int my_idx = -1;
                const char* lb = e->get_attr("data-lb-el");
                if (lb && *lb) my_idx = atoi(lb); // 57: doc re-parsed from the runtime's serialization (by this job or by an earlier one: a re-render job does not run scripts, so js_html is empty there); the stamp is the EL index
                else if (js_html.empty() && !j.reuse && js_walk_n < 2000) my_idx = js_walk_n; // 57: unmutated doc; ordinal == snapshot ordinal
                if (js_walk_n < 2000) js_walk_n++;
                if (my_idx >= 0) {
                    js_index_of[e.get()] = my_idx;
                    try { auto pp = e->get_placement(); if (pp.width > 0 && pp.height > 0) r.js_rects.push_back({my_idx, Rect{pp.x, pp.y, pp.width, pp.height}}); } catch (...) {}
                }
                auto kids = e->children();
                for (auto& c : kids) js_walk(c);
            };
            js_walk(doc->root());
        }
        auto els = doc->root()->select_all("a");
        for (auto& el : els) {
            const char* href = el->get_attr("href");
            if (!href || !*href) continue;
            auto* le = dynamic_cast<LinkEl*>(el.get());
            if (!le) continue;
            auto bx = le->boxes();
            // one entry per link: its first box, unioned with following boxes on the same line
            if (bx.empty()) continue;
            Rect u = bx[0];
            for (size_t i = 1; i < bx.size(); i++) if (bx[i].y == u.y) { int x1 = std::max(u.x + u.w, bx[i].x + bx[i].w); u.x = std::min(u.x, bx[i].x); u.w = x1 - u.x; }
            if (u.w < 2 || u.h < 2) continue;
            int jsidx = -1; { auto ij = js_index_of.find(el.get()); if (ij != js_index_of.end()) jsidx = ij->second; }
            r.links.push_back({u, href, -1, jsidx});
        }
        // forms and their controls
        auto formList = doc->root()->select_all("form");
        vector<litehtml::element::ptr> formEls(formList.begin(), formList.end());
        for (auto& fe : formEls) {
            FormInfo fi; const char* a = fe->get_attr("action"); const char* m = fe->get_attr("method");
            const char* en = fe->get_attr("enctype");
            fi.action = a ? a : ""; fi.method = lower(m ? m : "get"); fi.enctype = lower(en ? en : "");
            r.forms.push_back(fi);
        }
        auto formOf = [&](const litehtml::element::ptr& el) -> int {
            for (auto p = el->parent(); p; p = p->parent()) {
                const char* tn = p->get_tagName();
                if (tn && !strcmp(tn, "form"))
                    for (size_t i = 0; i < formEls.size(); i++) if (formEls[i] == p) return (int)i;
            }
            return -1;
        };
        vector<litehtml::element*> felems;   // parallel to r.fields, used to restore document order
        static const char* tags[] = {"input", "button", "textarea", "select"};
        for (int pass = 0; pass < 4; pass++) {
            auto els = doc->root()->select_all(tags[pass]);
            for (auto& el : els) {
                const char* tp = el->get_attr("type");
                string t = lower(tp ? tp : (pass == 0 ? "text" : "submit"));
                Field f; const char* nm = el->get_attr("name"); const char* vl = el->get_attr("value"); const char* ph = el->get_attr("placeholder");
                f.name = nm ? nm : ""; f.value = vl ? vl : ""; f.placeholder = ph ? ph : "";
                f.type = t; f.form = formOf(el); f.checked = el->get_attr("checked") != nullptr;
                if (pass == 0) {
                    f.text = (t == "text" || t == "search" || t == "url" || t == "email" || t == "tel" || t == "number" || t == "password");
                    f.submit = (t == "submit" || t == "image");
                    f.toggle = (t == "checkbox" || t == "radio");
                    f.file = (t == "file");
                    f.button = (t == "button" || t == "reset"); // 56
                } else if (pass == 1) { f.submit = (t == "submit"); f.button = (t == "button" || t == "reset"); } // 56
                else if (pass == 2) {
                    f.area = f.text = true; f.type = "textarea";
                    if (auto* te = dynamic_cast<TextareaEl*>(el.get())) f.value = te->initial;
                    if (!f.value.empty() && f.value[0] == '\n') f.value.erase(0, 1);
                } else {
                    f.select = true; f.type = "select";
                    for (auto& oe : el->select_all("option")) {
                        string label; oe->get_text(label);
                        size_t a0 = label.find_first_not_of(" \t\r\n"), b0 = label.find_last_not_of(" \t\r\n");
                        label = a0 == string::npos ? "" : label.substr(a0, b0 - a0 + 1);
                        const char* ov = oe->get_attr("value");
                        if (oe->get_attr("selected")) f.sel = (int)f.opts.size();
                        f.opts.push_back({ov ? ov : label, label});
                    }
                    if (f.opts.empty()) continue;
                    f.value = f.opts[f.sel].first;
                }
                bool keep = f.text || f.submit || f.toggle || f.file || f.select || f.button || t == "hidden"; // 56
                if (!keep) continue;
                int fi = (int)r.fields.size();
                r.fields.push_back(f); felems.push_back(el.get());
                if (t != "hidden") {
                    auto p = el->get_placement();
                    int jsidx = -1; { auto ij = js_index_of.find(el.get()); if (ij != js_index_of.end()) jsidx = ij->second; }
                    if (p.width >= 6 && p.height >= 6) r.links.push_back({Rect{p.x, p.y, p.width, p.height}, "", fi, jsidx});
                }
            }
        }
        {   // sort fields into document order (forms are submitted in page order), then fix the links' field indices
            std::unordered_map<litehtml::element*, int> ord; int n = 0;
            std::function<void(const litehtml::element::ptr&)> walk = [&](const litehtml::element::ptr& e) {
                ord[e.get()] = n++;
                for (auto& c : e->children()) walk(c);
            };
            walk(doc->root());
            vector<int> idx(r.fields.size());
            std::iota(idx.begin(), idx.end(), 0);
            std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) { return ord[felems[a]] < ord[felems[b]]; });
            vector<int> newpos(idx.size());
            vector<Field> sorted;
            for (size_t k = 0; k < idx.size(); k++) { newpos[idx[k]] = (int)k; sorted.push_back(r.fields[idx[k]]); }
            r.fields = std::move(sorted);
            for (auto& l : r.links) if (l.field >= 0) l.field = newpos[l.field];
        }
    } catch (...) {}
    std::sort(r.links.begin(), r.links.end(), [](const Link& a, const Link& b) { return a.r.y != b.r.y ? a.r.y < b.r.y : a.r.x < b.r.x; });
    r.ready = true;
    if (g_gen.load() != j.gen) { if (js_page) js_destroy_page(js_page); return; }
    std::lock_guard<std::mutex> lk(g_jobmx);
    g_res = std::move(r);
}
static void fail_job(const Job& j, const string& title, const string& msg) {
    g_deadline_ms = 0;
    g_cont.drop_caches();
    Job e; e.gen = j.gen; e.url = "about:error"; e.scale = j.scale; e.pw = j.pw; e.ph = j.ph; e.book = j.book;
    e.html = page_wrap("<h2>" + html_escape(title) + "</h2><p>" + html_escape(j.url) + "</p><p>" + msg +
                       "</p><p><a href=\"about:settings\">Open Settings</a> &nbsp;&nbsp; <a href=\"about:home\">Home</a></p>");
    g_guard_off = true;
    try { run_job(e); } catch (...) { LOG("could not even show the error page"); }
    g_guard_off = false;
}
static void worker_main() {
    tl_worker = true;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 8);   // page loading must never starve the UI or the rest of the system
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> lk(g_jobmx);
            g_jobcv.wait(lk, [] { return g_quit || g_has_job; });
            if (g_quit) return;
            j = g_job; g_has_job = false;
        }
        try { run_job(j); }
        catch (JobAbort& a) {
            if (a.kind == "time") { LOG("job stopped: time limit"); fail_job(j, "Stopped: this page took too long", "It was still loading after " + std::to_string(g_set.timeout_s) +
                " seconds, so I stopped it. You can give slow pages more time in Settings, or load less: turn off images or styles (or use Light mode)."); }
            else if (a.kind == "layout") { LOG("job stopped: layout check failed"); fail_job(j, "Stopped: this page can't be laid out safely", "The trial layout of this page crashed, so I did not run it for real. Try Light mode in Settings, or a text version of the site."); }
            else if (a.kind == "memory") { LOG("job stopped: memory"); fail_job(j, "Stopped: this page needs too much memory", "Loading it would have used more memory than is safe on this device, "
                "so I stopped before it could freeze the system. Try Light mode in Settings, or a text version of the site."); }
        }
        catch (std::bad_alloc&) { LOG("job stopped: bad_alloc"); fail_job(j, "Stopped: out of memory", "This page needed more memory than the device can spare. Try Light mode in Settings, or a text version of the site."); }
        catch (std::exception& e) { LOG("job failed: %s", e.what()); fail_job(j, "Could not load this page", html_escape(e.what())); }
        catch (...) { LOG("job crashed"); fail_job(j, "Could not load this page", "An unexpected error stopped the page loading."); }
    }
}
static void post_job(const Job& j) {
    std::lock_guard<std::mutex> lk(g_jobmx);
    g_job = j; g_has_job = true;
    g_jobcv.notify_one();
}

// ----------------------------------------------------------------------------------------------
// app state / UI
// ----------------------------------------------------------------------------------------------
struct HistEntry { string url; int scroll_y = 0; Post post; };
static vector<HistEntry> hist;
static int hidx = -1;

static SDL_Window* win = nullptr;
static SDL_Renderer* ren = nullptr;
static SDL_Texture* tex = nullptr;
static Rect topP, botP;
static int winW = 0, winH = 0, outW = 0, outH = 0;
static float U = 1.0f;

static litehtml::document::ptr doc;
static string cur_html, cur_final, cur_title, cur_info;
static vector<Link> links;
static vector<Field> g_fields;
static vector<FormInfo> g_forms;
static JsPage* g_js_page = nullptr;   // live JS runtime for current page (main thread only, Phase 4)
static vector<std::pair<int, Rect>> g_js_rects;
static bool g_js_rerender = false;
static long long g_input_events = 0;      // bumped for every key/touch/button the reader gives us (lets automatic re-renders know the reader is present)
static long long g_rr_post_ms = 0;        // when the last JS re-render job was posted     // a JS-mutation re-render job is in flight
static void js_destroy_active() { if (g_js_page) { js_destroy_page(g_js_page); g_js_page = nullptr; } g_js_rects.clear(); g_js_rerender = false; }
static bool chooser_on = false;   // dropdown / file-picker list is open
static int field_active = -1;   // index into g_fields of the text field being typed into, or -1 (address bar)
static int focus_link = -1;
static int page_w = 0, page_h = 0, scroll_x = 0, scroll_y = 0;
static int font_px = 20;      // effective px of default text (for drawing form values)
static int g_base_px = 20;    // default text size at 100% zoom (scaled to the panel)
static double zoom_scale() { return g_set.zoom / 100.0 * g_base_px / 16.0; }
static bool book_mode = false;   // device on its side: two rotated pages
static bool g_book_swap = false;   // book mode: put the other page on the touchscreen
static bool book_need_snap = false;   // after a free scroll, settle the page top on a line
static int book_break(int s);
static void book_goto(int y);
static int pending_scroll = 0;   // scroll position to apply when the next page arrives
static bool loading = false, top_dirty = true, bot_dirty = true;
static string addr; static bool addr_fresh = true;
static bool sym_mode = false, shift_on = false;
static bool run = true;
static string msg;  // transient message in the status row
static Uint32 msg_until = 0;

static void say(const string& s) { msg = s; msg_until = SDL_GetTicks() + 3000; bot_dirty = true; }

static string urlencode(const string& s) {
    string o; char b[4];
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
        else if (c == ' ') o += '+';
        else { snprintf(b, sizeof b, "%%%02X", c); o += b; }
    }
    return o;
}
static string normalize_input(string s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    if (a == string::npos) return "";
    s = s.substr(a, b - a + 1);
    if (s.rfind("about:", 0) == 0 || s.find("://") != string::npos) return s;
    bool space = s.find(' ') != string::npos;
    bool dot = s.find('.') != string::npos || s.rfind("localhost", 0) == 0;
    if (space || !dot) return "https://lite.duckduckgo.com/lite/?q=" + urlencode(s);
    return "https://" + s;
}

static void start_load(const string& url, bool reuse, const Post& post = Post()) {
    js_destroy_active();   // Phase 4: a new navigation ends the old page's JS
    Job j;
    j.gen = ++g_gen;
    j.url = url; j.post = post; j.reuse = reuse; j.scale = zoom_scale(); j.book = book_mode; j.pw = topP.w; j.ph = topP.h;
    if (reuse) { j.html = cur_html; j.final_url = cur_final; }
    loading = true; bot_dirty = true;
    post_job(j);
}
// Re-lay out a page after a JS mutation: same worker pipeline, but the live runtime stays ours.
static void js_apply_scroll_req(); // 59 fwd
static bool js_rerender_from_html(const string& html, const string& title) {
    if (html == cur_html) { js_apply_scroll_req(); return false; }   // byte-identical to what is on screen (scripts touched and restored the DOM, e.g. a scroll handler toggling a class): a re-layout would show nothing new
    js_apply_scroll_req(); // 59
    pending_scroll = scroll_y; // 59
    // 53: js-last.html debug dump removed (see about:jslog)
    Job j;
    j.gen = ++g_gen; j.url = cur_final; j.reuse = true; j.html = html; j.final_url = cur_final; j.title_override = title;
    j.scale = zoom_scale(); j.book = book_mode; j.pw = topP.w; j.ph = topP.h;
    if (g_js_page) { g_js_page->gen = j.gen; g_js_page->deadline = 0; }
    pending_scroll = scroll_y;   // 52: a JS rerender must not lose the reader's place
    g_js_rerender = true; loading = true; bot_dirty = true;
    g_rr_post_ms = now_ms();
    post_job(j);
    return true;
}
static string urldecode(const string& s) {
    string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size() + 0 && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) { o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16); i += 2; }
        else if (s[i] == '+') o += ' ';
        else o += s[i];
    }
    return o;
}
static string query_get(const string& url, const string& key) {
    size_t q = url.find('?');
    if (q == string::npos) return "";
    size_t p = q + 1;
    while (p <= url.size()) {
        size_t e = url.find('&', p); if (e == string::npos) e = url.size();
        string kv = url.substr(p, e - p); size_t eq = kv.find('=');
        if (kv.substr(0, eq) == key) return eq == string::npos ? "" : kv.substr(eq + 1);
        p = e + 1;
    }
    return "";
}
static void download_current() {
    if (g_dl_active.load()) { say("A download is already in progress"); return; }
    if (cur_html.empty()) { say("Nothing to download yet"); return; }
    ensure_downloads_dir();
    string name = sanitize_filename(cur_title.empty() ? string("page.html") : cur_title + ".html");
    string dest = downloads_dir() + "/" + name;
    FILE* f = fopen(dest.c_str(), "wb"); if (!f) { say("Could not save the page"); return; }
    fwrite(cur_html.data(), 1, cur_html.size(), f); fclose(f); say("Saved " + name);
}
static void apply_settings();
static void save_settings();
static void zoom_to(int pct);
static void navigate(const string& url, bool push = true, const Post& post = Post());
static void handle_about_action(const string& url) {
    if (url.rfind("about:history-clear", 0) == 0) { load_history_log(); g_histlog.clear(); save_history_log(); navigate("about:history", false); return; }
    if (url.rfind("about:history-remove?", 0) == 0) { load_history_log(); string u = urldecode(query_get(url, "u")); for (size_t i = 0; i < g_histlog.size(); i++) if (g_histlog[i].url == u) { g_histlog.erase(g_histlog.begin() + (long)i); break; } save_history_log(); navigate("about:history", false); return; }
    if (url.rfind("about:download?", 0) == 0) { string u = urldecode(query_get(url, "u")); say(start_download(u) ? "Downloading " + filename_from_url(u) : "A download is already in progress"); navigate("about:downloads", false); return; }
    if (url == "about:quit") { run = false; return; }
    if (url.rfind("about:remove?", 0) == 0) {
        string u = urldecode(query_get(url, "u"));
        auto bm = load_bookmarks();
        for (size_t i = 0; i < bm.size(); i++) if (bm[i].url == u) { bm.erase(bm.begin() + i); break; }
        save_bookmarks(bm);
        say("Bookmark removed");
        navigate("about:home", false);
        return;
    }
    if (url.rfind("about:set?", 0) == 0) {
        auto b = [&](const char* k, bool& v) { string x = query_get(url, k); if (!x.empty()) v = x != "0"; };
        b("images", g_set.images); b("css", g_set.css); b("cookies", g_set.cookies); b("safe", g_set.safe_layout); b("probe", g_set.probe); b("js", g_set.js);
        string tm = query_get(url, "timeout"); if (!tm.empty()) g_set.timeout_s = std::max(5, std::min(600, atoi(tm.c_str())));
        string o = query_get(url, "orient"); if (!o.empty()) g_set.book_cw = (o == "cw");
        string mk = query_get(url, "maxkb"); if (!mk.empty()) g_set.maxkb = std::max(100, atoi(mk.c_str()));
        string z = query_get(url, "zoom"); if (!z.empty()) { int p = atoi(z.c_str()); g_set.zoom = 0; zoom_to(p); }
        string l = query_get(url, "light");
        if (!l.empty()) { bool on = l != "0"; g_set.images = !on; g_set.css = !on; g_set.maxkb = on ? 300 : 8192; }
        string th = query_get(url, "theme");
        if (th == "paper") { g_set.light_bg = 0xffffff; g_set.light_fg = 0x222222; }
        else if (th == "sepia") { g_set.light_bg = 0xf4ecd8; g_set.light_fg = 0x3d2f1d; }
        else if (th == "dark") { g_set.light_bg = 0x16181d; g_set.light_fg = 0xe8eaed; }
        else if (th == "contrast") { g_set.light_bg = 0x000000; g_set.light_fg = 0xffffff; }
        uint32_t cc;
        string cfg = query_get(url, "fg"); if (!cfg.empty() && parse_color(urldecode(cfg), cc)) g_set.light_fg = cc;
        string cbg = query_get(url, "bg"); if (!cbg.empty() && parse_color(urldecode(cbg), cc)) g_set.light_bg = cc;
        string swp = query_get(url, "swapcol"); if (!swp.empty() && swp != "0") { uint32_t tc = g_set.light_fg; g_set.light_fg = g_set.light_bg; g_set.light_bg = tc; }
        save_settings(); apply_settings();
        navigate("about:settings", false);
    }
}
static void navigate(const string& url, bool push, const Post& post) {
    if (url.empty()) return;
    if (url == "about:jslog" && g_js_page && !g_js_page->log.empty()) {
        if (!g_js_log_all.empty()) g_js_log_all += "\n---\n";
        g_js_log_all += g_js_page->log;
        if (g_js_log_all.size() > 60000) g_js_log_all = g_js_log_all.substr(g_js_log_all.size() - 60000);
        g_js_page->log.clear();
    }
    if (url == "about:quit" || url.rfind("about:set?", 0) == 0 || url.rfind("about:remove?", 0) == 0 || url.rfind("about:history-clear", 0) == 0 || url.rfind("about:history-remove?", 0) == 0 || url.rfind("about:download?", 0) == 0) { handle_about_action(url); return; }
    record_history(url, url);
    pending_scroll = 0;
    if (push) {
        if (hidx >= 0 && hidx < (int)hist.size()) hist[hidx].scroll_y = scroll_y;
        hist.resize(hidx + 1);
        hist.push_back({url, 0, post});
        hidx = (int)hist.size() - 1;
    }
    addr = url.rfind("about:", 0) == 0 ? "" : url; addr_fresh = true;
    set_status("Loading...");
    start_load(url, false, post);
}
static void go_back() { if (hidx > 0) { hist[hidx].scroll_y = scroll_y; hidx--; navigate(hist[hidx].url, false, hist[hidx].post); pending_scroll = hist[hidx].scroll_y; } }
static void go_fwd() { if (hidx + 1 < (int)hist.size()) { hist[hidx].scroll_y = scroll_y; hidx++; navigate(hist[hidx].url, false, hist[hidx].post); pending_scroll = hist[hidx].scroll_y; } }
static void reload() { if (hidx >= 0) { int keep = scroll_y; navigate(hist[hidx].url, false, hist[hidx].post); pending_scroll = keep; } }
static void save_settings();
static void zoom_to(int pct) {
    static const int ZL[] = {50, 60, 70, 80, 90, 100, 115, 130, 150, 175, 200, 250, 300};
    pct = std::max(50, std::min(300, pct));
    if (pct == g_set.zoom) return;
    g_set.zoom = pct;
    TLOG("zoom %d", pct);
    font_px = (int)lround(16 * zoom_scale());
    save_settings();
    if (doc) { pending_scroll = scroll_y; start_load(cur_final, true); }
    say("Zoom " + std::to_string(pct) + "%");
    (void)ZL;
}
static void zoom(int d) {
    static const int ZL[] = {50, 60, 70, 80, 90, 100, 115, 130, 150, 175, 200, 250, 300};
    int n = (int)(sizeof ZL / sizeof ZL[0]), i = 0;
    for (int k = 0; k < n; k++) if (ZL[k] <= g_set.zoom) i = k;      // nearest step at or below the current zoom
    if (d > 0 && ZL[i] < g_set.zoom) i = std::min(n - 1, i + 1);     // (a pinch can land between steps)
    else if (d > 0) i = std::min(n - 1, i + 1);
    else if (d < 0 && ZL[i] == g_set.zoom) i = std::max(0, i - 1);
    zoom_to(ZL[i]);
}
static void toggle_bookmark() {
    if (hidx < 0) return;
    string url = hist[hidx].url;
    if (url.rfind("about:", 0) == 0) return;
    auto bm = load_bookmarks();
    for (size_t i = 0; i < bm.size(); i++)
        if (bm[i].url == url) { bm.erase(bm.begin() + i); save_bookmarks(bm); say("Bookmark removed"); return; }
    bm.push_back({url, cur_title.empty() ? url : cur_title});
    save_bookmarks(bm);
    say("Bookmarked");
}
static void clamp_scroll() {
    if (book_mode) { scroll_x = 0; scroll_y = std::max(0, std::min(scroll_y, std::max(0, page_h - 1))); return; }
    int maxy = std::max(0, page_h - topP.h), maxx = std::max(0, page_w - topP.w);
    scroll_y = std::max(0, std::min(maxy, scroll_y));
    scroll_x = std::max(0, std::min(maxx, scroll_x));
}
static void ensure_focus_visible() {
    if (focus_link < 0 || focus_link >= (int)links.size()) return;
    if (book_mode) {
        int y = links[focus_link].r.y, e1 = book_break(book_break(scroll_y));
        if (y < scroll_y || y >= e1) book_goto(y);
        top_dirty = true;
        return;
    }
    const Rect& r = links[focus_link].r;
    if (r.y < scroll_y + 20) scroll_y = r.y - topP.h / 4;
    else if (r.y + r.h > scroll_y + topP.h - 20) scroll_y = r.y + r.h - topP.h * 3 / 4;
    if (r.x < scroll_x) scroll_x = r.x - 20;
    else if (r.x + r.w > scroll_x + topP.w) scroll_x = r.x + r.w - topP.w + 20;
    clamp_scroll();
}
static void move_focus(int d) {
    if (links.empty()) return;
    if (focus_link < 0) {
        // start with the first link that is visible
        focus_link = 0;
        for (size_t i = 0; i < links.size(); i++) if (links[i].r.y >= scroll_y) { focus_link = (int)i; break; }
    } else focus_link = std::max(0, std::min((int)links.size() - 1, focus_link + d));
    ensure_focus_visible(); top_dirty = true;
}
static void activate_field(int fi);
static void submit_form(int form, int submit_field);
static void toggle_field(int fi);
static void open_chooser_select(int fi);
static void open_chooser_file(int fi);
// Push live field values (typed text, toggles, selects) into the JS snapshot. Links carry the field->element mapping.
static void js_sync_fields(JsPage* p) {
    if (!p || !p->ctx) return;
    for (auto& L : links) {
        if (L.field < 0 || L.field >= (int)g_fields.size() || L.js < 0) continue;
        const Field& f = g_fields[L.field];
        string v = f.value;
        if (f.select && f.sel >= 0 && f.sel < (int)f.opts.size()) v = f.opts[f.sel].first;
        js_eval(p, "if(typeof globalThis.__lb_fieldval!=='function'){globalThis.__lb_fieldval=function(i){var A=globalThis.__LB_EL__;var s=A?A[i]:null;if(!s)return '?';"
            "if(s.tag==='select'){var first='',sel=null,st=[i];while(st.length){var j=st.pop();var d=A[j];if(!d)continue;if(d.tag==='option'){var ov=d.attrs.value!==undefined?d.attrs.value:(d.textContent||'');if(first==='')first=ov;if(d.attrs.selected!==undefined)sel=ov;}var kk=d.kids||[];for(var q=0;q<kk.length;q++)st.push(kk[q]);}return(sel!==null?sel:first)+'|0';}"
            "if(s.tag==='textarea')return(s._own!==undefined?s._own:(s.textContent||''))+'|0';var c=0;if(s.tag==='input'&&(s.attrs.type==='checkbox'||s.attrs.type==='radio')&&s.attrs.checked!==undefined)c=1;return(s.attrs.value!==undefined?s.attrs.value:'')+'|'+c;};}", "fieldvaldef"); // 59fix2
        js_eval(p, "globalThis.__LB_FV__=globalThis.__lb_fieldval(" + std::to_string(L.js) + ");", "fieldval"); // 59
        string code = "globalThis.__lb_setfield&&globalThis.__lb_setfield(" + std::to_string(L.js) + "," + js_quote(v) + "," +
                      (f.checked ? "1" : "0") + "," + js_quote(v) + ");";
        string nv59 = v + "|" + (f.checked ? "1" : "0"); // 59
        string ov59 = "?"; // 59
        { JSValue gg59 = JS_GetGlobalObject(p->ctx); JSValue vv59 = JS_GetPropertyStr(p->ctx, gg59, "__LB_FV__"); ov59 = js_str(p->ctx, vv59); JS_FreeValue(p->ctx, vv59); JS_FreeValue(p->ctx, gg59); } // 59
        js_eval(p, code, "syncfield");
        if (!ov59.empty() && ov59 != "?" && ov59 != nv59) { LOG("lb59 syncfire js=%d ov=%s nv=%s", L.js, ov59.c_str(), nv59.c_str()); js_dispatch_event(p, L.js, "input"); js_dispatch_event(p, L.js, "change"); } // 59
    }
}
static void js_apply_scroll_req() {
    if (!g_js_page || !g_js_page->ctx) return;
    JSValue g = JS_GetGlobalObject(g_js_page->ctx);
    JSValue v = JS_GetPropertyStr(g_js_page->ctx, g, "__LB_SCROLL__");
    string sv = js_str(g_js_page->ctx, v);
    JS_FreeValue(g_js_page->ctx, v);
    JS_SetPropertyStr(g_js_page->ctx, g, "__LB_SCROLL__", JS_NewString(g_js_page->ctx, ""));
    JS_FreeValue(g_js_page->ctx, g);
    if (!sv.empty()) {
        int old59 = scroll_y; // 59
        scroll_y = atoi(sv.c_str());
        if (scroll_y < 0) scroll_y = 0;
        if (page_h > 0 && scroll_y > page_h) scroll_y = page_h;
        clamp_scroll();   // not past the last screenful: observers and scroll handlers must see a position the reader could actually be at
        if (scroll_y != old59) { top_dirty = true; LOG("lb59 scrollreq %d -> %d", old59, scroll_y); } // 59
    }
}
// Run a JS handler for element idx + event type. Returns true if the browser should NOT do its default action.
static bool js_event_dispatch(int idx, const string& type, bool has_default, bool& prevented, bool allow_rerender = true, const string& key = "") {
    prevented = false;
    if (!g_js_page || idx < 0 || loading) return false;
    JsPage* p = g_js_page; p->gen = g_gen.load();
    js_clear_state(p); // 59
    js_push_rects(p, g_js_rects, scroll_y, topP.h);
    js_sync_fields(p);
    JsClickRes r = js_dispatch_event(p, idx, type, key);
    if (!r.ok) return false;
    string html, nav, ttl; js_collect_state(p, html, nav, ttl);
    if (!nav.empty()) { string dest = resolve_url(cur_final, nav); if (dest != cur_final) { navigate(dest); return true; } }
    prevented = r.prevented;
    if (has_default && !prevented) return false;
    if (allow_rerender && !html.empty()) { js_rerender_from_html(html, ttl); return true; }
    return allow_rerender ? r.handled : false;
}
// Run a JS click handler for element idx. Returns true if the browser should NOT do its default action.
static bool js_click_dispatch(int idx, bool has_default, bool& prevented) {
    prevented = false;
    if (!g_js_page || idx < 0 || loading) return false;
    JsPage* p = g_js_page; p->gen = g_gen.load();
    js_clear_state(p);
    js_push_rects(p, g_js_rects, scroll_y, topP.h);
    js_sync_fields(p);
    LOG("lb click dispatch idx=%d has_default=%d", idx, (int)has_default);
    JsClickRes r = js_dispatch_click(p, idx);
    LOG("lb click dispatch -> ok=%d handled=%d prevented=%d", (int)r.ok, (int)r.handled, (int)r.prevented);
    if (!r.ok) return false;
    string html, nav, ttl; js_collect_state(p, html, nav, ttl);
    if (!nav.empty()) { string dest = resolve_url(cur_final, nav); if (dest != cur_final) { navigate(dest); return true; } }
    prevented = r.prevented;
    if (has_default && !prevented) return false;
    if (!html.empty()) { js_rerender_from_html(html, ttl); return true; }
    return r.handled;
}
// Enter in a text field. Pages with their own search or chat boxes have no <form>: they listen for the Enter key. So the page gets
// real keydown/keypress/keyup events first, and only if it did not navigate or claim the key does the form (if any) get submitted.
static void field_enter(int fi) {
    if (fi < 0 || fi >= (int)g_fields.size()) return;
    int jsidx = -1; for (auto& L : links) if (L.field == fi && L.js >= 0) { jsidx = L.js; break; }
    bool prevented = false;
    if (g_js_page && jsidx >= 0 && !loading) {
        static const char* seq[] = {"keydown", "keypress", "keyup"};
        for (int i = 0; i < 3 && g_js_page && !loading; i++) {
            bool pv = false;
            js_event_dispatch(jsidx, seq[i], false, pv, i == 2, "Enter");
            if (pv) { prevented = true; if (i == 0) break; }   // keydown claimed it: no keypress/keyup default, and no form submit
        }
        if (loading) return;   // the page navigated or is re-rendering itself
    }
    if (prevented) return;
    if (fi < (int)g_fields.size() && g_fields[fi].form >= 0) submit_form(g_fields[fi].form, -1);
    else if (jsidx < 0) submit_form(-1, -1);   // plain page, no form: keep the old explanation
}
static void open_focus() {
    if (focus_link < 0 || focus_link >= (int)links.size()) return;
    int fld = links[focus_link].field;
    if (fld >= 0 && fld < (int)g_fields.size()) {
        // Phase 4: a submit/button with a JS handler runs it first; preventDefault (or no form to submit) stops the default.
        if (g_fields[fld].submit && links[focus_link].js >= 0) {
            bool prev = false; bool has_def = g_fields[fld].form >= 0;
            if (js_click_dispatch(links[focus_link].js, has_def, prev)) return;
            if (has_def && g_js_page) {
                for (size_t fi = 0; fi < g_fields.size(); fi++) {
                    if (g_fields[fi].form != g_fields[fld].form) continue;
                    int fjs = -1; for (auto& L : links) if (L.field == (int)fi && L.js >= 0) { fjs = L.js; break; }
                    if (fjs < 0) continue;
                    bool pv = false;
                    if (js_event_dispatch(fjs, "input", false, pv, false)) return;
                    if (!g_js_page) return;
                    if (js_event_dispatch(fjs, "change", false, pv, false)) return;
                }
                int form_js = -1;
                if (g_js_page && g_js_page->ctx) {
                    string code = "globalThis.__LB_FORMJS__=(globalThis.__lb_formof?globalThis.__lb_formof(" + std::to_string(links[focus_link].js) + "):-1);";
                    js_eval(g_js_page, code, "formof");
                    JSValue gg = JS_GetGlobalObject(g_js_page->ctx);
                    JSValue vv = JS_GetPropertyStr(g_js_page->ctx, gg, "__LB_FORMJS__");
                    form_js = atoi(js_str(g_js_page->ctx, vv).c_str());
                    JS_FreeValue(g_js_page->ctx, vv); JS_FreeValue(g_js_page->ctx, gg);
                }
                LOG("lb59 form_js=%d form=%d", form_js, g_fields[fld].form); // 59
                if (g_js_page && form_js >= 0 && js_event_dispatch(form_js, "submit", true, prev)) return;
            }
        }
        if (g_fields[fld].text) { if (links[focus_link].js >= 0) { bool prev = false; if (js_click_dispatch(links[focus_link].js, true, prev)) return; } activate_field(fld); }
        else if (g_fields[fld].submit) { if (g_fields[fld].form >= 0) submit_form(g_fields[fld].form, fld); } // 55
        else if (g_fields[fld].toggle) { if (links[focus_link].js >= 0) { bool prev = false; if (js_click_dispatch(links[focus_link].js, true, prev)) return; } toggle_field(fld); }
        else if (g_fields[fld].select) { if (links[focus_link].js >= 0) { bool prev = false; if (js_click_dispatch(links[focus_link].js, true, prev)) return; } open_chooser_select(fld); }
        else if (g_fields[fld].file) open_chooser_file(fld);
        else if (links[focus_link].js >= 0) { bool prev = false; js_click_dispatch(links[focus_link].js, false, prev); } // 55: type=button
        return;
    }
    string href = links[focus_link].href;
    if (links[focus_link].js >= 0) { bool prev = false; if (js_click_dispatch(links[focus_link].js, true, prev)) return; }
    if (href.empty()) return;
    if (href[0] == '#') return;
    if (lower(href).rfind("javascript:", 0) == 0 || lower(href).rfind("mailto:", 0) == 0) { say("Link not supported"); return; }
    string dest = resolve_url(g_cont.disp_base, href);
    if (is_download_url(dest)) { say(start_download(dest) ? "Downloading " + filename_from_url(dest) : "A download is already in progress"); return; }
    navigate(dest);
}

// --- keyboard -----------------------------------------------------------------------------
enum { K_CHAR, K_SHIFT, K_BKSP, K_SYM, K_SPACE, K_GO, K_TEXT, K_CLEAR, K_HIDE, K_ENTER, K_LEFT, K_RIGHT };
struct Key { string label, out; float w; int kind; };
struct KeyRect { Rect r; Key k; };
static vector<KeyRect> keys, okeys;   // okeys: on-page-screen keyboard used in touch-browse mode while typing into a field
static Rect ovR;
struct Btn { Rect r; string label; int id; };
static vector<Btn> btns, tbtns, bbtns;   // bbtns: book-mode toolbar, in the rotated page's own coordinates
static Rect addrR, statusR, kbR;
enum { B_BACK, B_FWD, B_RELOAD, B_HOME, B_MARK, B_ZM, B_ZP, B_SWAP, B_QUIT, B_WIDE, B_KEYS, B_BOOK, B_FLIP, B_BSWAP, B_SETTINGS, B_HISTORY, B_DOWNLOAD };
static Rect physTouch, physOther, pageArea, barR;   // physical panels; page area; touch-mode toolbar
static bool span_mode = false;                      // touch mode + page spans both screens (no keyboard)
static bool touch_mode = false;
static bool kb_overlay() { return touch_mode && !span_mode && field_active >= 0; }
//                     // page on the touchscreen (tap/drag), keyboard on the other screen

static vector<vector<Key>> key_rows() {
    vector<vector<Key>> rows;
    auto chars = [](const char* s, bool up) { vector<Key> r; for (const char* p = s; *p; p++) { string c(1, (char)(up ? toupper((unsigned char)*p) : *p)); r.push_back({c, c, 1, K_CHAR}); } return r; };
    if (!sym_mode) {
        rows.push_back(chars("1234567890", false));
        rows.push_back(chars("qwertyuiop", shift_on));
        { auto r = chars("asdfghjkl", shift_on); r.push_back({"-", "-", 1, K_CHAR}); rows.push_back(r); }
        { vector<Key> r; r.push_back({"Shift", "", 1.5f, K_SHIFT}); auto c = chars("zxcvbnm", shift_on); r.insert(r.end(), c.begin(), c.end()); r.push_back({"Del", "", 1.5f, K_BKSP}); rows.push_back(r); }
    } else {
        rows.push_back(chars("1234567890", false));
        rows.push_back(chars(":/?=&%#@!+", false));
        rows.push_back(chars("_~.,;'()*$", false));
        { vector<Key> r; r.push_back({"Clear", "", 1.5f, K_CLEAR}); auto c = chars("\"<>[]{}", false); r.insert(r.end(), c.begin(), c.end()); r.push_back({"Del", "", 1.5f, K_BKSP}); rows.push_back(r); }
    }
    vector<Key> bottom;
    bottom.push_back({sym_mode ? "abc" : "?123", "", 1.5f, K_SYM});
    if (field_active >= 0) bottom.push_back({touch_mode ? "Hide" : "Addr", "", 1.5f, K_HIDE});
    else { bottom.push_back({"<", "", 0.75f, K_LEFT}); bottom.push_back({">", "", 0.75f, K_RIGHT}); }
    bottom.push_back({"/", "/", 1, K_CHAR});
    bottom.push_back({"space", " ", 3, K_SPACE});
    bottom.push_back((field_active >= 0 && g_fields[field_active].area) ? Key{"Enter", "\n", 1.5f, K_ENTER} : Key{".", ".", 1, K_CHAR});
    bottom.push_back({"Go", "", 2, K_GO});
    rows.push_back(bottom);
    return rows;
}
static void build_keys(const Rect& kb, vector<KeyRect>& out) {
    int g = std::max(2, (int)(5 * U));
    out.clear();
    auto rows = key_rows();
    int nr = (int)rows.size(), kh = (kb.h - g * (nr - 1)) / nr;
    for (int r = 0; r < nr; r++) {
        float tot = 0; for (auto& k : rows[r]) tot += k.w;
        float unit = (kb.w - g * (int)(rows[r].size() - 1)) / tot;
        float x = (float)kb.x;
        for (auto& k : rows[r]) {
            int w = (int)(unit * k.w);
            out.push_back({Rect{(int)x, kb.y + r * (kh + g), w, kh}, k});
            x += w + g;
        }
    }
}
static void layout_ui() {
    int PW = botP.w, PH = botP.h;
    int m = (int)(8 * U), g = std::max(2, (int)(5 * U));
    int y = m;
    addrR = {botP.x + m, botP.y + y, PW - 2 * m, (int)(56 * U)}; y += addrR.h + g;
    int bh = (int)(54 * U);
    btns.clear();
    struct { const char* l; int id; } bd[] = {{"Back", B_BACK}, {"Fwd", B_FWD}, {"Reload", B_RELOAD}, {"Home", B_HOME}, {"Mark", B_MARK}, {"History", B_HISTORY}, {"Download", B_DOWNLOAD},
                                              {"Zoom-", B_ZM}, {"Zoom+", B_ZP}, {"Swap", B_SWAP}, {"Book", B_BOOK}, {"Settings", B_SETTINGS}, {"Quit", B_QUIT}};
    int n = 13, per = (n + 1) / 2;   // two rows: larger buttons
    for (int i = 0; i < n; i++) {
        int row = i / per, col = i % per, cnt = std::min(per, n - row * per), bw = (PW - 2 * m - g * (cnt - 1)) / cnt;
        btns.push_back({Rect{botP.x + m + col * (bw + g), botP.y + y + row * (bh + g), bw, bh}, bd[i].l, bd[i].id});
    }
    y += 2 * bh + g;
    statusR = {botP.x + m, botP.y + y, PW - 2 * m, (int)(28 * U)}; y += statusR.h + g;
    kbR = {botP.x + m, botP.y + y, PW - 2 * m, PH - y - m};
    build_keys(kbR, keys);
}
struct BookGeo { int PWv, PHv, M, bar, Ht, textW; };
static BookGeo bgeo() {   // one portrait page = one screen turned 90 degrees
    BookGeo g;
    g.PWv = physTouch.h; g.PHv = physTouch.w;
    g.M = std::max(16, (int)(34 * U)); g.bar = (int)(64 * U);
    g.textW = g.PWv - 2 * g.M; g.Ht = g.PHv - g.bar - 2 * g.M;
    return g;
}
static vector<int> g_bstack;   // starts of the spreads before the current one
static int book_break(int s) {   // where the page that starts at doc-y `s` ends: never in the middle of a line or image if avoidable
    int H = bgeo().Ht, e = s + H;
    if (e >= page_h) return page_h;
    int best = INT_MAX;
    auto it = std::lower_bound(g_items.begin(), g_items.end(), std::make_pair(s + 1, INT_MIN));
    for (; it != g_items.end() && it->first < e; ++it) if (it->second > e) best = std::min(best, it->first);
    if (best != INT_MAX && best > s + H / 3) e = best;
    return e;
}
static void book_goto(int y) {   // make the spread containing doc-y current
    g_bstack.clear();
    int s = 0;
    for (int guard = 0; guard < 200000; guard++) {
        int e0 = book_break(s), e1 = book_break(e0);
        if (y < e1 || e1 >= page_h || e1 <= s) break;
        g_bstack.push_back(s); s = e1;
    }
    scroll_y = s;
}
static void book_next() {
    int e0 = book_break(scroll_y), e1 = book_break(e0);
    if (e1 >= page_h) { say("End of page"); return; }
    g_bstack.push_back(scroll_y); scroll_y = e1; focus_link = -1; top_dirty = true;
    TLOG("book spread %d", scroll_y);
}
static int snap_line(int y) {   // move y up to the top of the text line / image it falls in (so a page never starts mid-line)
    int Ht = bgeo().Ht, best = y;
    auto it = std::upper_bound(g_items.begin(), g_items.end(), std::make_pair(y, INT_MAX));
    while (it != g_items.begin()) {
        --it;
        if (it->first < y - Ht) break;
        if (it->second > y) best = std::min(best, it->first);
    }
    return (y - best > Ht / 2) ? y : best;
}
static void book_prev() {
    if (!g_bstack.empty()) { scroll_y = g_bstack.back(); g_bstack.pop_back(); }
    else if (scroll_y > 0) scroll_y = scroll_y > 2 * bgeo().Ht ? snap_line(scroll_y - 2 * bgeo().Ht) : 0;   // after free scrolling: back about one spread
    else { say("Start of page"); return; }
    focus_link = -1; top_dirty = true;
    TLOG("book spread %d", scroll_y);
}
static void collect_items() {   // dry run of the page drawing that records where every text line / image is
    g_items.clear();
    if (!doc) return;
    g_collect = true;
    Rect sc = FB.clip; FB.clip = Rect{0, 0, 0, 0};
    litehtml::position clip(0, 0, std::max(page_w, 1) + 64, page_h + 64);
    g_cont.clips.clear();
    doc->draw(0, 0, 0, &clip);
    FB.clip = sc; g_collect = false;
    std::sort(g_items.begin(), g_items.end());
}
static void layout_toolbar() {
    tbtns.clear(); bbtns.clear();
    if (book_mode) {   // the toolbar lives at the bottom of the (rotated) touch page, in page coordinates
        auto g = bgeo();
        int gp = std::max(2, (int)(5 * U)), m = (int)(6 * U);
        struct { const char* l; int id; } d[] = {{"Back", B_BACK}, {"Fwd", B_FWD}, {"Home", B_HOME}, {"Mark", B_MARK}, {"Zoom-", B_ZM}, {"Zoom+", B_ZP}, {"Swap", B_BSWAP}, {"Flip", B_FLIP}, {"Exit", B_KEYS}};
        int n = 9, bw = (g.PWv - 2 * m - gp * (n - 1)) / n;
        for (int i = 0; i < n; i++) bbtns.push_back({Rect{m + i * (bw + gp), g.PHv - g.bar + m, bw, g.bar - 2 * m}, d[i].l, d[i].id});
        return;
    }
    if (!touch_mode) return;
    int g = std::max(2, (int)(5 * U)), m = (int)(6 * U);
    struct { const char* l; int id; } d[] = {{"Back", B_BACK}, {"Fwd", B_FWD}, {"Reload", B_RELOAD}, {"Home", B_HOME}, {"Mark", B_MARK},
                                             {"Zoom-", B_ZM}, {"Zoom+", B_ZP}, {span_mode ? "Split" : "Wide", B_WIDE}, {"Book", B_BOOK}, {"Settings", B_SETTINGS}, {"Keys", B_KEYS}};
    int n = 11, bw = (barR.w - 2 * m - g * (n - 1)) / n;
    for (int i = 0; i < n; i++) tbtns.push_back({Rect{barR.x + m + i * (bw + g), barR.y + m, bw, barR.h - 2 * m}, d[i].l, d[i].id});
}
// mode 0: page on top screen, keyboard on touchscreen.  1: page on touchscreen (tap/drag), keyboard on the other screen.
// mode 2: page spans both screens (no keyboard), scroll/tap on the touchscreen.
static void apply_layout() {
    ovR = Rect();
    if (!touch_mode) { pageArea = physOther; topP = physOther; botP = physTouch; barR = Rect(); }
    else {
        int bh = (int)(64 * U);
        barR = {physTouch.x, physTouch.y + physTouch.h - bh, physTouch.w, bh};
        if (book_mode) {
            auto g = bgeo();
            pageArea = physOther; topP = {0, 0, g.textW, g.Ht}; barR = Rect(); botP = Rect();
        } else if (!span_mode) {
            pageArea = physTouch;
            int kbH = field_active >= 0 ? (int)(physTouch.h * 0.46f) : 0;   // keyboard overlay while typing into a page field
            topP = {physTouch.x, physTouch.y, physTouch.w, physTouch.h - bh - kbH};
            if (kbH) ovR = {physTouch.x, physTouch.y + physTouch.h - bh - kbH, physTouch.w, kbH};
            botP = physOther;
        } else {
            pageArea = physOther;
            topP = {physOther.x, physOther.y, physOther.w, physOther.h + physTouch.h - bh};   // virtual tall viewport
            botP = Rect();
        }
    }
    if (botP.w > 0) layout_ui();
    okeys.clear();
    if (kb_overlay()) build_keys(ovR, okeys);
    layout_toolbar(); clamp_scroll();
    FB.clip = {0, 0, FB.w, FB.h};
    fill_rect(FB.clip, 0x000000);
    top_dirty = bot_dirty = true;
}
static void set_mode(int m) {
    bool was_book = book_mode;
    touch_mode = m != 0; span_mode = m == 2; book_mode = m == 3;
    if (span_mode || book_mode) { field_active = -1; chooser_on = false; }     // no keyboard / lists in these modes
    apply_layout();
    if (was_book != book_mode && doc) { pending_scroll = scroll_y; start_load(cur_final, true); }   // the text width changes
    LOG("layout: %s", !touch_mode ? "normal (keyboard on touchscreen)" : book_mode ? "book (device on its side)" : span_mode ? "wide (page across both screens)" : "touch-browse (page on touchscreen)");
}
static void cycle_mode() { set_mode(!touch_mode ? 1 : book_mode ? 0 : span_mode ? 3 : 2); }
static void relayout_keys() {
    if (botP.w > 0) layout_ui();
    okeys.clear();
    if (kb_overlay()) build_keys(ovR, okeys);
}
static void activate_field(int fi) {
    if (fi < 0 || fi >= (int)g_fields.size()) return;
    if (span_mode || book_mode) set_mode(1);   // typing needs the keyboard: leave wide / book mode
    field_active = fi;
    apply_layout();
    for (size_t i = 0; i < links.size(); i++) if (links[i].field == fi) { focus_link = (int)i; break; }
    ensure_focus_visible();
    top_dirty = bot_dirty = true;
}
static void deactivate_field() { if (field_active >= 0) { field_active = -1; apply_layout(); } }
static int addr_cur = -1;   // address-bar insertion point (byte offset); -1 = at end (legacy append mode)
static size_t addr_cur_pos() { return addr_cur < 0 || (size_t)addr_cur > addr.size() ? addr.size() : (size_t)addr_cur; }
static void addr_move_cur(int d) {
    if (addr_fresh) { addr_cur = d < 0 ? 0 : (int)addr.size(); addr_fresh = false; bot_dirty = true; return; }
    size_t cur = addr_cur_pos();
    if (d < 0) { if (cur > 0) { cur--; while (cur > 0 && ((unsigned char)addr[cur] & 0xC0) == 0x80) cur--; } }
    else if (cur < addr.size()) { cur++; while (cur < addr.size() && ((unsigned char)addr[cur] & 0xC0) == 0x80) cur++; }
    addr_cur = (int)cur; bot_dirty = true;
}
static void addr_type(const string& s) {
    if (addr_fresh) { addr.clear(); addr_fresh = false; addr_cur = 0; }
    size_t cur = addr_cur_pos();
    addr.insert(cur, s); addr_cur = (int)(cur + s.size()); bot_dirty = true;
}
static void addr_bksp() {
    if (addr_fresh) { addr.clear(); addr_fresh = false; addr_cur = 0; }
    else {
        size_t cur = addr_cur_pos();
        if (cur > 0) { size_t p = cur - 1; while (p > 0 && ((unsigned char)addr[p] & 0xC0) == 0x80) p--; addr.erase(p, cur - p); addr_cur = (int)p; }
    }
    bot_dirty = true;
}
static void text_type(const string& t) {
    if (field_active >= 0) {
        g_fields[field_active].value += t; top_dirty = bot_dirty = true;
        static Uint32 lb_last_input_ms = 0;
        Uint32 now_ms2 = SDL_GetTicks();
        if (g_js_page && now_ms2 - lb_last_input_ms >= 800) {
            lb_last_input_ms = now_ms2;
            int fjs = -1; for (auto& L : links) if (L.field == field_active && L.js >= 0) { fjs = L.js; break; }
            if (fjs >= 0) { bool pv = false; js_event_dispatch(fjs, "input", false, pv, false); }
        }
    }
    else addr_type(t);
}
static void text_bksp() {
    if (field_active >= 0) {
        string& v = g_fields[field_active].value;
        while (!v.empty() && ((unsigned char)v.back() & 0xC0) == 0x80) v.pop_back();
        if (!v.empty()) v.pop_back();
        top_dirty = bot_dirty = true;
    } else addr_bksp();
}
static string read_file_str(const string& path, size_t cap, bool& ok) {
    ok = false; string out;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return out;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n < 0 || (size_t)n > cap) { fclose(f); return out; }
    out.resize((size_t)n);
    if (n && fread(&out[0], 1, (size_t)n, f) != (size_t)n) { fclose(f); out.clear(); return out; }
    fclose(f); ok = true; return out;
}
static string base_name(const string& p) { size_t i = p.find_last_of('/'); return i == string::npos ? p : p.substr(i + 1); }
static string guess_mime(const string& p) {
    string e = lower(p.substr(p.find_last_of('.') == string::npos ? p.size() : p.find_last_of('.') + 1));
    if (e == "jpg" || e == "jpeg") return "image/jpeg"; if (e == "png") return "image/png"; if (e == "gif") return "image/gif";
    if (e == "txt" || e == "log" || e == "md") return "text/plain"; if (e == "pdf") return "application/pdf";
    if (e == "html" || e == "htm") return "text/html"; if (e == "json") return "application/json"; if (e == "zip") return "application/zip";
    if (e == "wav") return "audio/wav"; if (e == "mp3") return "audio/mpeg"; if (e == "csv") return "text/csv";
    return "application/octet-stream";
}
static string crlf(const string& v) { string o; for (char c : v) { if (c == '\n') o += "\r\n"; else o += c; } return o; }
static void submit_form(int form, int submit_field) {
    if (form < 0 || form >= (int)g_forms.size()) { say("This field isn't inside a form"); return; }
    const FormInfo F = g_forms[form];
    bool has_file = false;
    for (auto& f : g_fields) if (f.form == form && f.file) has_file = true;
    bool multipart = F.method == "post" && (has_file || F.enctype.find("multipart") != string::npos);
    string action = F.action.empty() ? cur_final : resolve_url(g_cont.disp_base, F.action);
    auto included = [&](size_t i) {
        const Field& f = g_fields[i];
        if (f.form != form || f.name.empty()) return false;
        if (f.submit && (int)i != submit_field) return false;
        if ((f.type == "checkbox" || f.type == "radio") && !f.checked) return false;
        return true;
    };
    if (multipart) {
        string bd = "----LiteBrowserForm" + std::to_string((unsigned)rand()) + std::to_string((unsigned)SDL_GetTicks());
        string body;
        for (size_t i = 0; i < g_fields.size(); i++) {
            if (!included(i) || g_fields[i].button) continue; // 56
            const Field& f = g_fields[i];
            body += "--" + bd + "\r\nContent-Disposition: form-data; name=\"" + f.name + "\"";
            if (f.file) {
                string data;
                if (!f.filepath.empty()) {
                    bool ok = false; data = read_file_str(f.filepath, 20u << 20, ok);
                    if (!ok) { say("Can't read file (max 20 MB): " + base_name(f.filepath)); return; }
                }
                body += "; filename=\"" + base_name(f.filepath) + "\"\r\nContent-Type: " + (f.filepath.empty() ? "application/octet-stream" : guess_mime(f.filepath)) + "\r\n\r\n" + data + "\r\n";
            } else {
                string v = f.value;
                if ((f.type == "checkbox" || f.type == "radio") && v.empty()) v = "on";
                body += "\r\n\r\n" + crlf(v) + "\r\n";
            }
        }
        body += "--" + bd + "--\r\n";
        deactivate_field();
        navigate(action, true, Post{body, "multipart/form-data; boundary=" + bd});
        return;
    }
    string q;
    for (size_t i = 0; i < g_fields.size(); i++) {
        if (!included(i) || g_fields[i].button) continue; // 56
        const Field& f = g_fields[i];
        string v = f.value;
        if ((f.type == "checkbox" || f.type == "radio") && v.empty()) v = "on";
        if (!q.empty()) q += '&';
        q += urlencode(f.name) + "=" + urlencode(crlf(v));
    }
    deactivate_field();
    if (F.method == "post") navigate(action, true, Post{q, ""});
    else {
        size_t h = action.find('#'); if (h != string::npos) action.erase(h);
        size_t qm = action.find('?'); if (qm != string::npos) action.erase(qm);
        navigate(action + "?" + q);
    }
}
static void toggle_field(int fi) {
    Field& f = g_fields[fi];
    if (f.type == "radio") {
        for (auto& o : g_fields) if (o.type == "radio" && o.form == f.form && o.name == f.name) o.checked = false;
        f.checked = true;
    } else f.checked = !f.checked;
    top_dirty = true;
}

// --- chooser: a scrollable list used for <select> dropdowns and as the file picker -----------------
struct Choice { string label; int kind; };   // kind: 0 option/file, 1 directory, 2 parent directory
static bool chooser_files = false, c_drag = false, c_moved = false;
static int chooser_field = -1, csel = 0, cscroll = 0, c_y0 = 0, c_x0 = 0, c_ly = 0;
static vector<Choice> citems;
static string cdir;
static int c_rh() { return std::max(30, (int)(50 * U)); }
static int c_cancel_w() { return (int)(130 * U); }
static Rect chooser_rect() { return touch_mode ? topP : Rect{kbR.x, kbR.y, kbR.w, kbR.h}; }
static void chooser_clamp() { Rect R = chooser_rect(); int vh = R.h - c_rh(); int mx = std::max(0, (int)citems.size() * c_rh() - vh); cscroll = std::max(0, std::min(mx, cscroll)); }
static void chooser_show_sel() {
    Rect R = chooser_rect(); int vh = R.h - c_rh(), top = csel * c_rh();
    if (top < cscroll) cscroll = top; else if (top + c_rh() > cscroll + vh) cscroll = top + c_rh() - vh;
    chooser_clamp();
}
static void close_chooser() { chooser_on = false; c_drag = false; top_dirty = bot_dirty = true; }
static void list_dir(const string& dir) {
    citems.clear(); cdir = dir; csel = 0; cscroll = 0;
    if (dir != "/") citems.push_back({"..", 2});
    vector<std::pair<string, bool>> ents;
    if (DIR* d = opendir(dir.c_str())) {
        while (struct dirent* e = readdir(d)) {
            string n = e->d_name;
            if (n.empty() || n[0] == '.') continue;
            struct stat st; string full = dir + (dir.back() == '/' ? "" : "/") + n;
            if (stat(full.c_str(), &st) != 0) continue;
            ents.push_back({n, S_ISDIR(st.st_mode)});
            if (ents.size() > 3000) break;
        }
        closedir(d);
    }
    std::sort(ents.begin(), ents.end(), [](const std::pair<string, bool>& a, const std::pair<string, bool>& b) { if (a.second != b.second) return a.second > b.second; return lower(a.first) < lower(b.first); });
    for (auto& e : ents) citems.push_back({e.second ? e.first + "/" : e.first, e.second ? 1 : 0});
}
static void chooser_open_common() {
    if (span_mode || book_mode) set_mode(1);
    deactivate_field();
    chooser_on = true; c_drag = false;
    apply_layout();
    chooser_show_sel();
    top_dirty = bot_dirty = true;
}
static void open_chooser_select(int fi) {
    const Field& f = g_fields[fi];
    chooser_files = false; chooser_field = fi; citems.clear();
    for (auto& o : f.opts) citems.push_back({o.second.empty() ? "(blank)" : o.second, 0});
    csel = f.sel; cscroll = 0;
    chooser_open_common();
}
static void open_chooser_file(int fi) {
    const Field& f = g_fields[fi];
    chooser_files = true; chooser_field = fi;
    string start = getenv("BR_UPLOAD_DIR") ? getenv("BR_UPLOAD_DIR") : g_dir;
    if (!f.filepath.empty()) { size_t i = f.filepath.find_last_of('/'); if (i != string::npos && i > 0) start = f.filepath.substr(0, i); }
    list_dir(start);
    chooser_open_common();
}
static void chooser_pick(int i) {
    if (!chooser_on || i < 0 || i >= (int)citems.size() || chooser_field < 0 || chooser_field >= (int)g_fields.size()) return;
    Field& f = g_fields[chooser_field];
    TLOG("chooser pick %d", i);
    if (!chooser_files) { f.sel = i; f.value = f.opts[i].first; close_chooser(); return; }
    const Choice c = citems[i];
    if (c.kind == 2) {
        string p = cdir; while (p.size() > 1 && p.back() == '/') p.pop_back();
        size_t sl = p.find_last_of('/');
        list_dir(sl == string::npos || sl == 0 ? "/" : p.substr(0, sl));
    } else if (c.kind == 1) {
        string nm = c.label; nm.pop_back();
        list_dir(cdir + (cdir.back() == '/' ? "" : "/") + nm);
    } else {
        f.filepath = cdir + (cdir.back() == '/' ? "" : "/") + c.label;
        f.value = c.label;
        close_chooser();
        return;
    }
    top_dirty = bot_dirty = true;
}
static void press_key(const Key& k) {
    switch (k.kind) {
        case K_CHAR: case K_SPACE: case K_TEXT:
            text_type(k.out);
            if (shift_on && k.kind == K_CHAR) { shift_on = false; relayout_keys(); }
            break;
        case K_SHIFT: shift_on = !shift_on; relayout_keys(); break;
        case K_SYM: sym_mode = !sym_mode; relayout_keys(); break;
        case K_BKSP: text_bksp(); break;
        case K_LEFT: addr_move_cur(-1); break;
        case K_RIGHT: addr_move_cur(1); break;
        case K_ENTER: text_type("\n"); break;
        case K_CLEAR: if (field_active >= 0) g_fields[field_active].value.clear(); else { addr.clear(); addr_fresh = false; addr_cur = -1; } break;
        case K_HIDE: deactivate_field(); break;
        case K_GO:
            if (field_active >= 0) field_enter(field_active);
            else { string u = normalize_input(addr); if (!u.empty()) navigate(u); }
            break;
    }
    bot_dirty = top_dirty = true;
}
static void press_button(int id) {
    if (chooser_on) close_chooser();
    switch (id) {
        case B_BACK: go_back(); break; case B_FWD: go_fwd(); break; case B_RELOAD: reload(); break;
        case B_HOME: navigate("about:home"); break; case B_MARK: toggle_bookmark(); break;
        case B_ZM: zoom(-1); break; case B_ZP: zoom(1); break; case B_QUIT: run = false; break;
        case B_SWAP: set_mode(1); break;
        case B_WIDE: set_mode(span_mode ? 1 : 2); break;
        case B_KEYS: set_mode(0); break;
        case B_BOOK: set_mode(3); break;
        case B_HISTORY: navigate("about:history"); break;
        case B_DOWNLOAD: download_current(); break;
        case B_SETTINGS: navigate("about:settings"); break;
        case B_BSWAP: g_book_swap = !g_book_swap; TLOG("book swap %d", (int)g_book_swap); top_dirty = true; say("Pages swapped between the screens"); break;
        case B_FLIP: g_set.book_cw = !g_set.book_cw; TLOG("book flip %d", (int)g_set.book_cw); save_settings(); top_dirty = true; break;
    }
    bot_dirty = true;
}

// --- drawing --------------------------------------------------------------------------------
static const uint32_t C_BG = 0x16181d, C_KEY = 0x343a46, C_KEYSP = 0x232f45, C_PRESS = 0x5b8def, C_GO = 0x2e8b57, C_TXT = 0xf0f0f0;
static int g_press_key = -1, g_press_btn = -1;

static void draw_label_center(const Rect& r, const string& s, int px, uint32_t c, bool bold = false) {
    Font* f = ui_font(px, bold);
    int w = (int)text_w(f, s.c_str());
    while (w > r.w - 6 && px > 10) { px--; f = ui_font(px, bold); w = (int)text_w(f, s.c_str()); }   // long labels shrink to fit their button
    draw_str(f, s.c_str(), r.x + (r.w - w) / 2, r.y + (r.h + f->xh) / 2, c);
}
static void draw_keys(const vector<KeyRect>& ks) {
    for (size_t i = 0; i < ks.size(); i++) {
        auto& k = ks[i];
        uint32_t c = k.k.kind == K_CHAR || k.k.kind == K_SPACE || k.k.kind == K_TEXT ? C_KEY : C_KEYSP;
        if (k.k.kind == K_GO) c = C_GO;
        if (k.k.kind == K_SHIFT && shift_on) c = 0x7a5c1e;
        if ((int)i == g_press_key) c = C_PRESS;
        fill_rect(k.r, c);
        bool special = k.k.kind != K_CHAR;
        draw_label_center(k.r, k.k.label, (int)((special ? 24 : 34) * U), C_TXT, k.k.kind == K_GO);
    }
}
static vector<string> wrap_lines(const Font* f, const string& text, int width) {
    vector<string> out; size_t pos = 0;
    for (;;) {
        size_t nl = text.find('\n', pos);
        string para = text.substr(pos, nl == string::npos ? string::npos : nl - pos), line;
        size_t p = 0;
        for (;;) {
            size_t sp = para.find(' ', p);
            string word = para.substr(p, sp == string::npos ? string::npos : sp - p + 1);
            if (line.empty() || text_w(f, (line + word).c_str()) <= width) line += word;
            else { out.push_back(line); line = word; }
            while (line.size() > 1 && text_w(f, line.c_str()) > width) {   // a single word wider than the box: break it
                size_t cut = line.size();
                while (cut > 1 && text_w(f, line.substr(0, cut).c_str()) > width) { cut--; while (cut > 1 && ((unsigned char)line[cut] & 0xC0) == 0x80) cut--; }
                out.push_back(line.substr(0, cut)); line = line.substr(cut);
            }
            if (sp == string::npos) break;
            p = sp + 1;
        }
        out.push_back(line);
        if (nl == string::npos) break;
        pos = nl + 1;
    }
    return out;
}
static void draw_chooser(const Rect& R) {
    int rh = c_rh();
    FB.clip = R;
    fill_rect(R, C_BG);
    fill_rect({R.x, R.y, R.w, rh}, 0x0d0f13);
    Font* hf = ui_font((int)(24 * U), true);
    Rect cb = {R.x + R.w - c_cancel_w() - 6, R.y + 5, c_cancel_w(), rh - 10};
    FB.clip = isect(R, {R.x, R.y, R.w - c_cancel_w() - 12, rh});
    string title = chooser_files ? "Choose a file:  " + cdir : "Choose an option";
    int tw = (int)text_w(hf, title.c_str()), tx = R.x + 12;
    if (tw > R.w - c_cancel_w() - 40) tx = R.x + R.w - c_cancel_w() - 24 - tw;   // keep the end of long paths visible
    draw_str(hf, title.c_str(), tx, R.y + (rh + hf->xh) / 2, C_TXT);
    FB.clip = R;
    fill_rect(cb, 0x6b2b2b);
    draw_label_center(cb, "Cancel", (int)(22 * U), C_TXT);
    FB.clip = isect(R, {R.x, R.y + rh, R.w, R.h - rh});
    Font* lf = ui_font((int)(26 * U));
    for (int i = 0; i < (int)citems.size(); i++) {
        int y = R.y + rh + i * rh - cscroll;
        if (y + rh < R.y + rh || y > R.y + R.h) continue;
        fill_rect({R.x, y, R.w, rh - 1}, i == csel ? 0x2a3d63 : (i % 2 ? 0x1c1f26 : 0x16181d));
        draw_str(lf, citems[i].label.c_str(), R.x + 16, y + (rh + lf->xh) / 2, citems[i].kind ? 0x8ec5ff : C_TXT);
    }
    FB.clip = R;
}
static void draw_field_overlay(const Rect& R, int oy, int li) {
    const Link& L = links[li];
    int fi = L.field;
    if (fi < 0 || fi >= (int)g_fields.size()) return;
    const Field& f = g_fields[fi];
    const Rect& r = L.r;
    Rect d = {R.x + r.x - scroll_x, R.y + r.y - scroll_y - oy, r.w, r.h};
    if (isect(d, R).h <= 0) return;
    bool active = fi == field_active;
    Font* ff = ui_font(std::max(10, font_px));
    FB.clip = R;
    if (f.toggle) {
        if (f.type == "radio") {
            int rad = std::max(3, std::min(d.w, d.h) / 2 - 1), cx = d.x + d.w / 2, cy = d.y + d.h / 2;
            fill_circle(cx, cy, rad, 0xffffff); fill_circle(cx, cy, rad, 0x767676, true);
            if (f.checked) fill_circle(cx, cy, std::max(2, rad - 3), 0x2f6fe0);
        } else if (f.checked) {
            fill_rect({d.x + 3, d.y + 3, d.w - 6, d.h - 6}, 0x2f6fe0);
        }
        return;
    }
    if (f.submit) return;
    if (active) { uint32_t bc = 0x2f6fe0; fill_rect({d.x - 1, d.y - 1, d.w + 2, 2}, bc); fill_rect({d.x - 1, d.y + d.h - 1, d.w + 2, 2}, bc); fill_rect({d.x - 1, d.y - 1, 2, d.h + 2}, bc); fill_rect({d.x + d.w - 1, d.y - 1, 2, d.h + 2}, bc); }
    if (f.select || f.file) {
        string txt = f.select ? (f.sel < (int)f.opts.size() ? f.opts[f.sel].second : "") : (f.filepath.empty() ? "Choose file..." : base_name(f.filepath));
        Rect in = {d.x + 6, d.y + 2, d.w - (f.select ? 30 : 12), d.h - 4};
        FB.clip = isect(R, in);
        draw_str(ff, txt.c_str(), in.x, d.y + (d.h + ff->xh) / 2, (f.file && f.filepath.empty()) ? 0x666666 : 0x111111);
        FB.clip = R;
        if (f.select) { int ax = d.x + d.w - 14, ay = d.y + d.h / 2 - 3; for (int k = 0; k < 6; k++) fill_rect({ax - 5 + k, ay + k, 11 - 2 * k, 1}, 0x444444); }
        return;
    }
    string shown = f.value;
    if (f.type == "password") { size_t n = 0; for (unsigned char c : f.value) if ((c & 0xC0) != 0x80) n++; shown.assign(n, '*'); }
    Rect in = {d.x + 6, d.y + 3, d.w - 12, d.h - 6};
    FB.clip = isect(R, in);
    if (f.area) {
        int lh = ff->ascent + ff->descent + 2, vis = std::max(1, in.h / lh);
        auto lines = wrap_lines(ff, shown.empty() ? f.placeholder : shown, in.w - 4);
        int start = (active && !shown.empty()) ? std::max(0, (int)lines.size() - vis) : 0;
        for (int i = 0; i < vis && start + i < (int)lines.size(); i++)
            draw_str(ff, lines[start + i].c_str(), in.x, in.y + i * lh + ff->ascent, shown.empty() ? 0x8a8a8a : 0x111111);
        if (active) {
            auto cl = shown.empty() ? vector<string>{""} : lines;
            int ci = std::min(vis - 1, (int)cl.size() - 1 - (shown.empty() ? 0 : start));
            fill_rect({in.x + (int)text_w(ff, cl.back().c_str()) + 1, in.y + std::max(0, ci) * lh, 2, lh}, 0x111111);
        }
    } else {
        const string& txt = shown.empty() ? f.placeholder : shown;
        int tw = (int)text_w(ff, txt.c_str()), tx = in.x;
        if (tw > in.w - 4) tx = in.x + in.w - 4 - tw;
        draw_str(ff, txt.c_str(), tx, d.y + (d.h + ff->xh) / 2, shown.empty() ? 0x8a8a8a : 0x111111);
        if (active) fill_rect({shown.empty() ? in.x : tx + tw + 1, d.y + 4, 2, d.h - 8}, 0x111111);
    }
    FB.clip = R;
}
static string field_label() {
    if (field_active < 0 || field_active >= (int)g_fields.size()) return "";
    const Field& f = g_fields[field_active];
    return !f.placeholder.empty() ? f.placeholder : !f.name.empty() ? f.name : "text field";
}
static void draw_bottom() {
    FB.clip = botP;
    fill_rect(botP, C_BG);
    // address bar
    fill_rect(addrR, 0x0d0f13);
    Rect inner = {addrR.x + 2, addrR.y + 2, addrR.w - 4, addrR.h - 4};
    fill_rect(inner, 0x262b35);
    Font* af = ui_font((int)(30 * U));
    FB.clip = isect(botP, {inner.x + 6, inner.y, inner.w - 12, inner.h});
    int tw = (int)text_w(af, addr.c_str());
    int tx = inner.x + 10;
    if (tw > inner.w - 28) tx = inner.x + inner.w - 18 - tw;
    if (addr_fresh && !addr.empty()) fill_rect({tx - 2, inner.y + 6, tw + 4, inner.h - 12}, 0x3a5fa8);
    if (addr.empty() && addr_fresh) draw_str(af, "type a web address or search...", tx, inner.y + (inner.h + af->xh) / 2, 0x7d8594);
    draw_str(af, addr.c_str(), tx, inner.y + (inner.h + af->xh) / 2, field_active >= 0 ? 0x7d8594 : C_TXT);
    if (!addr_fresh && field_active < 0) {
        size_t cur = addr_cur_pos();
        int cx = tx + (cur >= addr.size() ? tw : (int)text_w(af, addr.substr(0, cur).c_str()));
        fill_rect({cx + 2, inner.y + 8, 2, inner.h - 16}, C_TXT);
    }
    FB.clip = botP;
    // buttons
    for (auto& b : btns) {
        fill_rect(b.r, b.id == g_press_btn ? C_PRESS : (b.id == B_QUIT ? 0x6b2b2b : C_KEYSP));
        draw_label_center(b.r, b.label, (int)(22 * U), C_TXT);
    }
    // status row
    string st = (SDL_GetTicks() < msg_until && !msg.empty()) ? msg : (loading ? loading_text() : cur_title + (cur_info.empty() ? "" : "   [" + cur_info + "]"));
    if (field_active >= 0 && !loading && !(SDL_GetTicks() < msg_until && !msg.empty())) st = "Typing in: " + field_label();
    Font* sf = ui_font((int)(20 * U));
    FB.clip = isect(botP, statusR);
    draw_str(sf, st.c_str(), statusR.x + 4, statusR.y + (statusR.h + sf->xh) / 2, loading ? 0xf5c542 : 0x9aa4b5);
    if (loading) fill_rect({statusR.x, statusR.y + statusR.h - 3, statusR.w * g_pct.load() / 100, 3}, 0xf5c542);
    FB.clip = botP;
    // keyboard
    if (!touch_mode) { if (chooser_on) draw_chooser(chooser_rect()); else draw_keys(keys); }
    else {   // in touch-browse mode the keyboard is not touchable on this screen
        fill_rect(kbR, 0x0f1115);
        Rect a = {kbR.x, kbR.y + kbR.h / 2 - (int)(40 * U), kbR.w, (int)(40 * U)}, b = {kbR.x, kbR.y + kbR.h / 2, kbR.w, (int)(40 * U)};
        if (field_active >= 0) {
            draw_label_center(a, "Typing: the keyboard is on the touchscreen", (int)(26 * U), C_TXT, true);
            draw_label_center(b, "Tap Go to submit, Hide to close it", (int)(24 * U), 0xc8d0dc);
        } else {
            draw_label_center(a, "Touch-browse mode: the page is on the touchscreen", (int)(26 * U), C_TXT, true);
            draw_label_center(b, "Tap a text box to type, or Keys (Select+X) for the address bar", (int)(24 * U), 0xc8d0dc);
        }
    }
}
static void draw_doc_piece(const Rect& R, int oy, uint32_t bg) {   // one rectangle of the page (used for book pages)
    FB.clip = R;
    fill_rect(R, bg);
    if (!doc) return;
    litehtml::position clip(R.x, R.y, R.w, R.h);
    g_cont.clips.clear();
    doc->draw(0, R.x - scroll_x, R.y - scroll_y - oy, &clip);
    FB.clip = R;
    if (focus_link >= 0 && focus_link < (int)links.size()) {
        const Rect& r = links[focus_link].r;
        Rect d = {R.x + r.x - scroll_x - 3, R.y + r.y - scroll_y - oy - 2, r.w + 6, r.h + 4};
        fill_rect(d, 0xff8c00, 50);
        fill_rect({d.x, d.y, d.w, 2}, 0xff8c00); fill_rect({d.x, d.y + d.h - 2, d.w, 2}, 0xff8c00);
        fill_rect({d.x, d.y, 2, d.h}, 0xff8c00); fill_rect({d.x + d.w - 2, d.y, 2, d.h}, 0xff8c00);
    }
    for (size_t li = 0; li < links.size(); li++) draw_field_overlay(R, oy, (int)li);
}
static int ktouch() { return (g_set.book_cw ? 0 : 1) ^ (g_book_swap ? 1 : 0); }   // which of the two pages is on the touchscreen
static bool book_map(int x, int y, int& vx, int& vy, int& page) {   // screen point -> point on a rotated page
    auto g = bgeo(); Rect P;
    if (physTouch.has(x, y)) { P = physTouch; page = ktouch(); }
    else if (physOther.has(x, y)) { P = physOther; page = 1 - ktouch(); }
    else return false;
    int lx = x - P.x, ly = y - P.y;
    if (!g_set.book_cw) { vx = ly; vy = (g.PHv - 1) - lx; } else { vx = (g.PWv - 1) - ly; vy = lx; }
    return true;
}
static void virt_to_dev(int page, int vx, int vy, int& x, int& y) {
    auto g = bgeo(); const Rect& P = page == ktouch() ? physTouch : physOther; int lx, ly;
    if (!g_set.book_cw) { ly = vx; lx = (g.PHv - 1) - vy; } else { ly = (g.PWv - 1) - vx; lx = vy; }
    x = P.x + lx; y = P.y + ly;
}
static vector<uint32_t> g_bookbuf;
static void draw_book() {
    auto g = bgeo();
    bool cw = g_set.book_cw;
    int ys[2], ye[2];
    ys[0] = scroll_y; ye[0] = book_break(ys[0]); ys[1] = ye[0]; ye[1] = book_break(ys[1]);
    vector<uint32_t> real; real.swap(FB.px);
    int rw = FB.w, rh = FB.h;
    g_bookbuf.assign((size_t)g.PWv * g.PHv, 0xFF000000u);
    FB.px.swap(g_bookbuf); FB.w = g.PWv; FB.h = g.PHv;       // draw on a portrait canvas, then rotate it onto a screen
    const uint32_t paper = g_set.css ? 0xf4ecd8 : g_set.light_bg;
    for (int k = 0; k < 2; k++) {
        Rect full = {0, 0, g.PWv, g.PHv};
        FB.clip = full; fill_rect(full, paper);
        if (doc && ye[k] > ys[k]) draw_doc_piece(Rect{g.M, g.M, g.textW, ye[k] - ys[k]}, ys[k] - scroll_y, paper);
        FB.clip = full;
        bool on_left = (k == ktouch()) ? cw : !cw;   // which physical side this page is on
        for (int i = 0; i < 18; i++) fill_rect({on_left ? g.PWv - 1 - i : i, 0, 1, g.PHv}, 0x000000, (18 - i) * 2);   // shading at the spine
        Rect B = {0, g.PHv - g.bar, g.PWv, g.bar};
        if (k == ktouch()) {
            fill_rect(B, C_BG);
            for (auto& b : bbtns) {
                fill_rect(b.r, b.id == g_press_btn ? C_PRESS : (b.id == B_KEYS ? C_GO : C_KEYSP));
                draw_label_center(b.r, b.label, (int)(20 * U), C_TXT);
            }
        } else {
            fill_rect(B, g_set.css ? 0xe6dcc0 : blend_color(g_set.light_bg, g_set.light_fg, 12));
            Font* f = ui_font((int)(20 * U));
            string pct = std::to_string(page_h > 0 ? (int)((int64_t)ys[k] * 100 / page_h) : 0) + "%";
            int pw = (int)text_w(f, pct.c_str());
            FB.clip = Rect{g.M, B.y, g.PWv - 2 * g.M - pw - 16, B.h};
            string foot = loading ? loading_text() : cur_title;
            draw_str(f, foot.c_str(), g.M, B.y + (B.h + f->xh) / 2, g_set.css ? 0x5a4d36 : g_set.light_fg);
            FB.clip = full;
            draw_str(f, pct.c_str(), g.PWv - g.M - pw, B.y + (B.h + f->xh) / 2, g_set.css ? 0x5a4d36 : g_set.light_fg);
        }
        const Rect& P = (k == ktouch()) ? physTouch : physOther;   // rotate-blit this page onto its screen
        for (int dy = 0; dy < P.h; dy++) {
            uint32_t* dst = &real[(size_t)(P.y + dy) * rw + P.x];
            for (int dx = 0; dx < P.w; dx++) {
                int vx, vy;
                if (!cw) { vx = dy; vy = (g.PHv - 1) - dx; } else { vx = (g.PWv - 1) - dy; vy = dx; }
                dst[dx] = FB.px[(size_t)vy * g.PWv + vx];
            }
        }
    }
    FB.px.swap(g_bookbuf);       // keep the canvas allocation for next time
    FB.px.swap(real);            // and put the real framebuffer back
    FB.w = rw; FB.h = rh; FB.clip = {0, 0, rw, rh};
}
static void draw_top() {
    if (book_mode) { draw_book(); return; }
    vector<std::pair<Rect, int>> pieces;   // (screen rect, virtual y offset of that rect)
    if (span_mode) {
        pieces.push_back({physOther, 0});
        pieces.push_back({Rect{physTouch.x, physTouch.y, physTouch.w, physTouch.h - barR.h}, physOther.h});
    } else pieces.push_back({topP, 0});
    for (auto& pc : pieces) {
        const Rect R = pc.first; const int oy = pc.second;
        FB.clip = R;
        fill_rect(R, g_set.css ? 0xFFFFFF : g_set.light_bg);
        if (doc) {
            litehtml::position clip(R.x, R.y, R.w, R.h);
            g_cont.clips.clear();
            doc->draw(0, R.x - scroll_x, R.y - scroll_y - oy, &clip);
            FB.clip = R;
            if (focus_link >= 0 && focus_link < (int)links.size()) {
                const Rect& r = links[focus_link].r;
                Rect d = {R.x + r.x - scroll_x - 3, R.y + r.y - scroll_y - oy - 2, r.w + 6, r.h + 4};
                fill_rect(d, 0xff8c00, 50);
                fill_rect({d.x, d.y, d.w, 2}, 0xff8c00); fill_rect({d.x, d.y + d.h - 2, d.w, 2}, 0xff8c00);
                fill_rect({d.x, d.y, 2, d.h}, 0xff8c00); fill_rect({d.x + d.w - 2, d.y, 2, d.h}, 0xff8c00);
            }
            for (size_t li = 0; li < links.size(); li++) draw_field_overlay(R, oy, (int)li);
            if (page_h > topP.h) {   // scroll indicator, in virtual coordinates
                int bh = std::max(20, (int)((int64_t)topP.h * topP.h / page_h));
                int by = (int)((int64_t)(topP.h - bh) * scroll_y / std::max(1, page_h - topP.h));
                fill_rect({R.x + R.w - 6, R.y + by - oy, 5, bh}, g_set.css ? 0x000000 : g_set.light_fg, 90);
            }
        } else if (oy == 0) {
            Font* f = ui_font(28);
            draw_str(f, loading ? "Loading..." : "No page", R.x + 30, R.y + 60, g_set.css ? 0x555555 : blend_color(g_set.light_fg, g_set.light_bg, 35));
        }
    }
    if (chooser_on && touch_mode) draw_chooser(topP);
    if (loading) { Rect first = span_mode ? physOther : topP; FB.clip = first; fill_rect({first.x, first.y, first.w * g_pct.load() / 100, 4}, 0xf5c542); }
    if (kb_overlay()) { FB.clip = ovR; fill_rect(ovR, C_BG); draw_keys(okeys); }
    if (touch_mode) {
        FB.clip = barR;
        fill_rect(barR, C_BG);
        for (auto& b : tbtns) {
            fill_rect(b.r, b.id == g_press_btn ? C_PRESS : (b.id == B_KEYS ? C_GO : C_KEYSP));
            draw_label_center(b.r, b.label, (int)(24 * U), C_TXT);
        }
    }
}
static void present() {
    auto upd = [](const Rect& a) { SDL_Rect r{a.x, a.y, a.w, a.h}; SDL_UpdateTexture(tex, &r, &FB.px[(size_t)r.y * FB.w + r.x], FB.w * 4); };
    if (top_dirty) { draw_top(); top_dirty = false; upd(pageArea); if (span_mode || book_mode) upd(physTouch); }
    if (bot_dirty && botP.w <= 0) bot_dirty = false;
    if (bot_dirty) { draw_bottom(); bot_dirty = false; SDL_Rect r{botP.x, botP.y, botP.w, botP.h}; SDL_UpdateTexture(tex, &r, &FB.px[(size_t)r.y * FB.w + r.x], FB.w * 4); }
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, tex, nullptr, nullptr);
    SDL_RenderPresent(ren);
}

// --- input ----------------------------------------------------------------------------------
static Uint32 bksp_next = 0; static bool bksp_held = false;
// touch-browse gestures: drag scrolls (with a flick), a tap on a link opens it
static bool g_drag = false, g_dragging = false;
static int g_x0 = 0, g_y0 = 0, g_lx = 0, g_ly = 0;
static Uint32 g_lt = 0;
static float g_vx = 0, g_vy = 0, fling_vx = 0, fling_vy = 0;

// screen point -> page-viewport point (handles the page being split over both screens in span mode)
static bool page_point(int x, int y, int& px, int& py) {
    if (!span_mode) { if (!topP.has(x, y)) return false; px = x - topP.x; py = y - topP.y; return true; }
    Rect low{physTouch.x, physTouch.y, physTouch.w, physTouch.h - barR.h};
    if (low.has(x, y)) { px = x - low.x; py = y - low.y + physOther.h; return true; }
    if (physOther.has(x, y)) { px = x - physOther.x; py = y - physOther.y; return true; }
    return false;
}
static bool page_to_screen(int vx, int vy, int& x, int& y) {   // inverse, for the test hooks
    if (!span_mode) { x = topP.x + vx; y = topP.y + vy; return true; }
    if (vy >= physOther.h) { x = physTouch.x + vx; y = physTouch.y + vy - physOther.h; return true; }
    x = physOther.x + vx; y = physOther.y + vy; return true;
}
static void tap_page(int x, int y) {
    int px = 0, py = 0;
    if (!page_point(x, y, px, py)) return;
    int dx = px + scroll_x, dy = py + scroll_y, pad = std::max(6, (int)(10 * U));
    for (int i = (int)links.size() - 1; i >= 0; i--) {
        const Rect& r = links[i].r;
        if (dx >= r.x - pad && dx < r.x + r.w + pad && dy >= r.y - pad && dy < r.y + r.h + pad) {
            focus_link = i; top_dirty = true;
            open_focus();
            return;
        }
    }
    if (g_js_page && !loading) {
        for (int i = (int)g_js_rects.size() - 1; i >= 0; i--) {
            const Rect& r = g_js_rects[i].second;
            if (dx >= r.x && dx < r.x + r.w && dy >= r.y && dy < r.y + r.h) { bool prev = false; js_click_dispatch(g_js_rects[i].first, false, prev); return; }
        }
    }
}
static bool b_drag = false, b_moved = false;
static int b_axis = 0;           // 0 undecided, 1 vertical (scroll), 2 horizontal (turn page)
static Uint32 b_lt = 0;
static float b_vel = 0;
static int b_vx0 = 0, b_vy0 = 0, b_vxl = 0, b_vyl = 0, b_page = 0;
static void book_tap(int vx, int vy, int page) {
    auto g = bgeo();
    int e0 = book_break(scroll_y);
    int ys = page == 0 ? scroll_y : e0, ye = page == 0 ? e0 : book_break(e0);
    if (vx < g.M - 8 || vx >= g.PWv - g.M + 8 || vy < g.M - 8 || vy >= g.M + (ye - ys) + 8) return;
    int dx = vx - g.M, dy = vy - g.M + ys, pad = std::max(6, (int)(10 * U));
    for (int i = (int)links.size() - 1; i >= 0; i--) {
        const Rect& r = links[i].r;
        if (dx >= r.x - pad && dx < r.x + r.w + pad && dy >= r.y - pad && dy < r.y + r.h + pad) { focus_link = i; top_dirty = true; open_focus(); return; }
    }
    if (g_js_page && !loading) {
        for (int i = (int)g_js_rects.size() - 1; i >= 0; i--) {
            const Rect& r = g_js_rects[i].second;
            if (dx >= r.x && dx < r.x + r.w && dy >= r.y && dy < r.y + r.h) { bool prev = false; js_click_dispatch(g_js_rects[i].first, false, prev); return; }
        }
    }
}
static std::map<long long, std::pair<float, float>> g_fingers;
static bool g_pinch = false;
static float g_pinch_d0 = 0;
static void pointer_down(int x, int y) {
    g_press_key = g_press_btn = -1;
    if (book_mode) {
        int vx, vy, pg; auto g = bgeo();
        if (!book_map(x, y, vx, vy, pg)) return;
        if (pg == ktouch() && vy >= g.PHv - g.bar) {
            for (auto& b : bbtns) if (b.r.has(vx, vy)) { g_press_btn = b.id; top_dirty = true; press_button(b.id); return; }
            return;
        }
        b_drag = true; b_moved = false; b_axis = 0; b_vel = 0; b_lt = SDL_GetTicks(); fling_vx = fling_vy = 0;
        b_vx0 = b_vxl = vx; b_vy0 = b_vyl = vy; b_page = pg;
        return;
    }
    if (touch_mode) {
        fling_vx = fling_vy = 0;
        if (kb_overlay())
            for (size_t i = 0; i < okeys.size(); i++)
                if (okeys[i].r.has(x, y)) {
                    g_press_key = (int)i;
                    Key k = okeys[i].k;
                    if (k.kind == K_BKSP) { bksp_held = true; bksp_next = SDL_GetTicks() + 450; }
                    press_key(k);
                    top_dirty = true;
                    return;
                }
        for (auto& b : tbtns) if (b.r.has(x, y)) { g_press_btn = b.id; top_dirty = true; press_button(b.id); return; }
        if (chooser_on) {
            if (chooser_rect().has(x, y)) { c_drag = true; c_moved = false; c_x0 = x; c_y0 = c_ly = y; }
            return;
        }
        { int px, py; if (page_point(x, y, px, py)) { g_drag = true; g_dragging = false; g_x0 = g_lx = x; g_y0 = g_ly = y; g_lt = SDL_GetTicks(); g_vx = g_vy = 0; } }
        return;
    }
    if (chooser_on) {
        if (chooser_rect().has(x, y)) { c_drag = true; c_moved = false; c_x0 = x; c_y0 = c_ly = y; return; }
    }
    if (addrR.has(x, y)) { deactivate_field(); addr_fresh = true; bot_dirty = true; return; }
    for (auto& b : btns) if (b.r.has(x, y)) { g_press_btn = b.id; press_button(b.id); bot_dirty = true; return; }
    for (size_t i = 0; i < keys.size(); i++)
        if (keys[i].r.has(x, y)) {
            g_press_key = (int)i;
            Key k = keys[i].k;   // copy: press_key may rebuild the layout
            if (k.kind == K_BKSP) { bksp_held = true; bksp_next = SDL_GetTicks() + 450; }
            press_key(k);
            bot_dirty = true;
            return;
        }
}
static void pointer_move(int x, int y) {
    if (book_mode) {
        int vx, vy, pg;
        if (!b_drag || !book_map(x, y, vx, vy, pg)) return;
        if (!b_moved && std::abs(vx - b_vx0) + std::abs(vy - b_vy0) > std::max(8, (int)(14 * U))) {
            b_moved = true;
            b_axis = std::abs(vy - b_vy0) > std::abs(vx - b_vx0) ? 1 : 2;   // lock to the first direction the finger takes
        }
        if (b_moved && b_axis == 1) {   // vertical drag: scroll the text, the page follows the finger
            Uint32 now = SDL_GetTicks();
            float dt = std::max(1, (int)(now - b_lt)) / 1000.0f;
            int dy = vy - b_vyl;
            scroll_y -= dy; clamp_scroll(); g_bstack.clear(); top_dirty = true;
            b_vel = 0.6f * b_vel + 0.4f * (-dy / dt);
            b_lt = now;
        }
        b_vxl = vx; b_vyl = vy;
        return;
    }
    if (c_drag) {
        if (!c_moved && std::abs(y - c_y0) > std::max(8, (int)(14 * U))) c_moved = true;
        if (c_moved) { cscroll -= y - c_ly; c_ly = y; chooser_clamp(); top_dirty = bot_dirty = true; }
        return;
    }
    if (!g_drag) return;
    int slop = std::max(8, (int)(14 * U));
    if (!g_dragging && std::abs(x - g_x0) + std::abs(y - g_y0) > slop) g_dragging = true;
    if (!g_dragging) return;
    Uint32 now = SDL_GetTicks();
    float dt = std::max(1, (int)(now - g_lt)) / 1000.0f;
    int dx = x - g_lx, dy = y - g_ly;
    scroll_y -= dy; scroll_x -= dx; clamp_scroll(); top_dirty = true;
    g_vy = 0.6f * g_vy + 0.4f * (-dy / dt);
    g_vx = 0.6f * g_vx + 0.4f * (-dx / dt);
    g_lx = x; g_ly = y; g_lt = now;
}
static void pointer_up() {
    if (book_mode) {
        if (b_drag) {
            b_drag = false;
            int dvx = b_vxl - b_vx0, dvy = b_vyl - b_vy0;
            if (!b_moved) book_tap(b_vx0, b_vy0, b_page);
            else if (b_axis == 2 && std::abs(dvx) >= std::max(40, (int)(60 * U)) && std::abs(dvx) > std::abs(dvy)) { if (dvx < 0) book_next(); else book_prev(); }
            else if (b_axis == 1) {
                if (SDL_GetTicks() - b_lt < 90) fling_vy = std::max(-4000.f, std::min(4000.f, b_vel));   // flick: keep scrolling
                book_need_snap = true;
            }
        }
        g_press_key = g_press_btn = -1; top_dirty = true;
        return;
    }
    if (c_drag) {
        c_drag = false;
        if (!c_moved) {
            Rect R = chooser_rect();
            if (c_y0 < R.y + c_rh()) { if (c_x0 > R.x + R.w - c_cancel_w() - 12) close_chooser(); }
            else chooser_pick((c_y0 - (R.y + c_rh()) + cscroll) / c_rh());
        }
        g_press_key = g_press_btn = -1; top_dirty = bot_dirty = true;
        return;
    }
    if (g_drag) {
        if (!g_dragging) tap_page(g_x0, g_y0);
        else if (SDL_GetTicks() - g_lt < 90) { fling_vy = std::max(-4000.f, std::min(4000.f, g_vy)); fling_vx = std::max(-4000.f, std::min(4000.f, g_vx)); }
        g_drag = g_dragging = false;
    }
    g_press_key = g_press_btn = -1; bksp_held = false; bot_dirty = true;
    if (touch_mode) top_dirty = true;
}

static int to_px_x(float v) { return (int)(v * outW / std::max(1, winW)); }
static int to_px_y(float v) { return (int)(v * outH / std::max(1, winH)); }

static SDL_GameController* pads[8];
static bool btn_select = false;
static bool want_shot = false;
static int axis_y = 0, axis_x = 0;
static bool dpad_up = false, dpad_down = false;
static bool swap_ab = false;
static void chooser_pad(int b) {
    if (swap_ab) { if (b == SDL_CONTROLLER_BUTTON_A) b = SDL_CONTROLLER_BUTTON_B; else if (b == SDL_CONTROLLER_BUTTON_B) b = SDL_CONTROLLER_BUTTON_A; }
    if (b == SDL_CONTROLLER_BUTTON_DPAD_UP) csel = std::max(0, csel - 1);
    else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) csel = std::min((int)citems.size() - 1, csel + 1);
    else if (b == SDL_CONTROLLER_BUTTON_A) { chooser_pick(csel); return; }
    else if (b == SDL_CONTROLLER_BUTTON_B) { close_chooser(); return; }
    chooser_show_sel(); top_dirty = bot_dirty = true;
}
static void pad_button(SDL_GameControllerButton b) {
    if (swap_ab) { if (b == SDL_CONTROLLER_BUTTON_A) b = SDL_CONTROLLER_BUTTON_B; else if (b == SDL_CONTROLLER_BUTTON_B) b = SDL_CONTROLLER_BUTTON_A; }
    switch (b) {
        case SDL_CONTROLLER_BUTTON_A: if (btn_select) want_shot = true; else open_focus(); break;
        case SDL_CONTROLLER_BUTTON_B:
            if (btn_select && book_mode) { g_book_swap = !g_book_swap; top_dirty = true; say("Pages swapped between the screens"); }
            else go_back();
            break;
        case SDL_CONTROLLER_BUTTON_X: if (btn_select) cycle_mode(); else go_fwd(); break;
        case SDL_CONTROLLER_BUTTON_Y:
            if (btn_select) {   // quick data saver: images + styles off / on
                bool on = g_set.images || g_set.css;
                g_set.images = g_set.css = !on; g_set.maxkb = on ? 300 : 8192;
                save_settings(); apply_settings();
                say(on ? "Light mode ON (no images or styles)" : "Light mode off");
                reload();
            } else reload();
            break;
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT: move_focus(-1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: move_focus(1); break;
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
            if (btn_select) zoom(-1); else if (book_mode) book_prev(); else { scroll_y -= topP.h * 9 / 10; clamp_scroll(); top_dirty = true; } break;
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
            if (btn_select) zoom(1); else if (book_mode) book_next(); else { scroll_y += topP.h * 9 / 10; clamp_scroll(); top_dirty = true; } break;
        case SDL_CONTROLLER_BUTTON_START: if (btn_select) run = false; else navigate("about:home"); break;
        default: break;
    }
}

static void take_result() {
    Result r;
    {
        std::lock_guard<std::mutex> lk(g_jobmx);
        if (!g_res.ready) return;
        if (g_res.gen != g_gen.load()) { JsPage* stale = g_res.js_page; g_res = Result(); if (stale) js_destroy_page(stale); return; }
        r = std::move(g_res); g_res = Result();
    }
    bool was_js_rerender = g_js_rerender;
    if (was_js_rerender) {
        g_js_rerender = false;
        if (r.js_page) { js_destroy_page(g_js_page); g_js_page = r.js_page; }
        if (g_js_page) g_js_page->gen = r.gen;
        g_js_rects = r.js_rects;
    } else {
        js_destroy_active();
        if (r.js_page) { g_js_page = r.js_page; g_js_rects = r.js_rects; }
    }
    if (!was_js_rerender && r.final_url == cur_final && r.fields.size() == g_fields.size())   // same page re-laid out (zoom): keep typed text
        for (size_t i = 0; i < r.fields.size(); i++) {
            Field& n = r.fields[i]; const Field& o = g_fields[i];
            if (n.type == o.type && (n.text || n.select || n.toggle || n.file)) { n.value = o.value; n.sel = o.sel; n.checked = o.checked; n.filepath = o.filepath; }
        }
    g_fields = r.fields; g_forms = r.forms;
    doc = r.doc; cur_html = r.html; cur_final = r.final_url; cur_title = r.title; if (!r.reuse) cur_info = r.info;
    g_cont.disp_base = r.base; links = r.links; focus_link = -1;
    page_w = r.width; page_h = r.height;
    scroll_y = pending_scroll; pending_scroll = 0;
    scroll_x = 0; clamp_scroll();
    if (g_js_page) js_push_rects(g_js_page, g_js_rects, scroll_y, topP.h); // 54: new runtime starts with empty RECTS
    if (book_mode) { collect_items(); book_goto(scroll_y); }
    loading = false; top_dirty = bot_dirty = true;
    if (getenv("BR_FOCUS")) { focus_link = std::min((int)links.size() - 1, atoi(getenv("BR_FOCUS"))); }
    if (hidx >= 0 && cur_final != "about:home" && !cur_final.empty() && hist[hidx].url != cur_final) {
        // redirected: show the final address
    }
    if (cur_final.rfind("about:", 0) != 0) { addr = cur_final; addr_fresh = true; }
    if (chooser_on) close_chooser();
    if (field_active >= 0) { field_active = -1; apply_layout(); }
    LOG("loaded %s (%dx%d, %zu links, %zu fields) [%s]", cur_final.c_str(), page_w, page_h, links.size(), g_fields.size(), cur_info.c_str());
}

int main(int argc, char** argv) {
    g_debug = getenv("BR_DEBUG") && atoi(getenv("BR_DEBUG"));
    g_tlog = getenv("BR_TEST_LOG") && atoi(getenv("BR_TEST_LOG"));
    setvbuf(stdout, nullptr, _IOLBF, 0);
    {   // directory of the executable
        char* p = SDL_GetBasePath();
        if (p) { g_dir = p; while (g_dir.size() > 1 && g_dir.back() == '/') g_dir.pop_back(); SDL_free(p); }
    }
    bool native = false, fullscreen = false; string start_url;
    for (int i = 1; i < argc; i++) {
        string a = argv[i];
        if (a == "--native") native = true;
        else if (a == "--fullscreen") fullscreen = true;
        else if (a == "--auto" || a == "--single" || a == "--dual" || a == "--side" || a == "--stack") {}
        else if (a[0] != '-') start_url = a;
    }
    swap_ab = getenv("BR_SWAP_AB") && atoi(getenv("BR_SWAP_AB"));
    g_insecure = getenv("BR_INSECURE") && atoi(getenv("BR_INSECURE"));
    if (getenv("BR_UA") && *getenv("BR_UA")) g_ua = getenv("BR_UA");
    g_cookie_path = g_dir + "/cookies.txt";
    load_settings();
    if (getenv("BR_COOKIES") && !atoi(getenv("BR_COOKIES"))) g_set.cookies = false;     // environment overrides the saved setting
    if (getenv("BR_IMAGES") && !atoi(getenv("BR_IMAGES"))) g_set.images = false;
    apply_settings();
    {   // never let one page take the whole device down: stop jobs at a soft RSS limit, and cap the heap as a backstop
        size_t mem_kb = 0; char ln[160];
        if (FILE* mf = fopen("/proc/meminfo", "r")) { while (fgets(ln, sizeof ln, mf)) if (sscanf(ln, "MemTotal: %zu kB", &mem_kb) == 1) break; fclose(mf); }
        if (!mem_kb) mem_kb = 1024 * 1024;
        size_t soft = std::max<size_t>(150 * 1024, std::min<size_t>(mem_kb * 45 / 100, 900 * 1024));
        size_t hard = std::max<size_t>(256 * 1024, std::min<size_t>(mem_kb * 75 / 100, 1500 * 1024));
        if (getenv("BR_MEM_MB")) { hard = (size_t)atoi(getenv("BR_MEM_MB")) * 1024; soft = hard * 6 / 10; }
        if (getenv("BR_TEST_MEM_KB")) soft = (size_t)atoi(getenv("BR_TEST_MEM_KB"));
        g_mem_soft_kb = soft;
        struct rlimit rl; rl.rlim_cur = rl.rlim_max = (rlim_t)hard * 1024;
        setrlimit(RLIMIT_DATA, &rl);
        LOG("memory: %zu MB total; a page is stopped at %zu MB, heap capped at %zu MB", mem_kb / 1024, soft / 1024, hard / 1024);
    }
    curl_global_init(CURL_GLOBAL_DEFAULT);
    {
        vector<string> cas;
        if (getenv("BR_CA")) cas.push_back(getenv("BR_CA"));
        cas.push_back(g_dir + "/cacert.pem");
        for (const char* p : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem", "/etc/ssl/ca-bundle.pem"}) cas.push_back(p);
        for (auto& c : cas) { FILE* f = fopen(c.c_str(), "rb"); if (f) { fclose(f); g_cainfo = c; break; } }
        LOG("CA bundle: %s", g_cainfo.empty() ? "(none, libcurl default)" : g_cainfo.c_str());
    }
    load_fonts();

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) { LOG("SDL_Init: %s", SDL_GetError()); return 1; }
    LOG("SDL video driver: %s, displays: %d", SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "?", SDL_GetNumVideoDisplays());
    SDL_Rect db{0, 0, 1024, 768};
    int W = 1024, H = 768;
    if (const char* ws = getenv("BR_WINDOW")) sscanf(ws, "%dx%d", &W, &H);
    if (native || fullscreen) { if (SDL_GetDisplayBounds(0, &db) == 0) { W = db.w; H = db.h; } }
    Uint32 wf = SDL_WINDOW_SHOWN | (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    win = SDL_CreateWindow("Lite Browser", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, W, H, wf);
    if (!win) { LOG("SDL_CreateWindow: %s", SDL_GetError()); return 1; }
    ren = SDL_CreateRenderer(win, -1, 0);
    if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren) { LOG("SDL_CreateRenderer: %s", SDL_GetError()); return 1; }
    SDL_GetWindowSize(win, &winW, &winH);
    SDL_GetRendererOutputSize(ren, &outW, &outH);
    LOG("window %dx%d output %dx%d", winW, winH, outW, outH);
    FB.w = outW; FB.h = outH; FB.px.assign((size_t)FB.w * FB.h, 0xFF000000u);
    tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, FB.w, FB.h);
    if (!tex) { LOG("SDL_CreateTexture: %s", SDL_GetError()); return 1; }

    // panel layout
    string lay = getenv("BR_LAYOUT") ? getenv("BR_LAYOUT") : (FB.w >= FB.h * 18 / 10 ? "side" : "stack");
    Rect p1, p2;
    if (lay == "side") { p1 = {0, 0, FB.w / 2, FB.h}; p2 = {FB.w / 2, 0, FB.w - FB.w / 2, FB.h}; }
    else { p1 = {0, 0, FB.w, FB.h / 2}; p2 = {0, FB.h / 2, FB.w, FB.h - FB.h / 2}; }
    bool swp = getenv("BR_SWAP") && atoi(getenv("BR_SWAP"));
    topP = swp ? p2 : p1; botP = swp ? p1 : p2;
    U = std::max(0.45f, std::min(2.0f, std::min(botP.w / 1024.0f, botP.h / 768.0f)));
    g_base_px = std::max(14, (int)(20 * std::min(topP.w / 1024.0f, 1.5f)));
    font_px = (int)lround(16 * zoom_scale());
    LOG("layout %s top=%d,%d %dx%d bottom=%d,%d %dx%d ui-scale %.2f", lay.c_str(), topP.x, topP.y, topP.w, topP.h, botP.x, botP.y, botP.w, botP.h, U);

    if (const char* gdb = getenv("BR_GCDB")) { int n = SDL_GameControllerAddMappingsFromFile(gdb); LOG("controller db %s: %d", gdb, n); }
    for (int i = 0; i < SDL_NumJoysticks() && i < 8; i++) if (SDL_IsGameController(i)) { pads[i] = SDL_GameControllerOpen(i); LOG("pad %d: %s", i, SDL_GameControllerName(pads[i])); }
    SDL_StartTextInput();

    std::thread worker(worker_main);
    physOther = topP; physTouch = botP; pageArea = topP;
    int m0 = getenv("BR_TOUCH") ? atoi(getenv("BR_TOUCH")) : 0;
    set_mode(m0 < 0 ? 0 : m0 > 3 ? 3 : m0);
    string home = getenv("BR_HOME") ? getenv("BR_HOME") : "about:home";
    navigate(start_url.empty() ? home : normalize_input(start_url));

    vector<string> taps;   // test hook: BR_TAPS="k:a,k:b,b:Back,w" (key label / button label / wait a frame)
    if (const char* t = getenv("BR_TAPS")) { string a = t; size_t p = 0; while (p <= a.size()) { size_t q = a.find(',', p); if (q == string::npos) q = a.size(); taps.push_back(a.substr(p, q - p)); p = q + 1; } }
    size_t tap_i = 0; int tap_wait = 0;
    const char* shot = getenv("BR_SHOT");
    int shot_frames = 0;
    Uint32 last = SDL_GetTicks();
    while (run) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
                case SDL_KEYDOWN: case SDL_MOUSEBUTTONDOWN: case SDL_FINGERDOWN: case SDL_MOUSEWHEEL: case SDL_JOYBUTTONDOWN: case SDL_CONTROLLERBUTTONDOWN: case SDL_JOYHATMOTION: g_input_events++; break;
                default: break;
            }
            switch (e.type) {
                case SDL_QUIT: run = false; break;
                case SDL_MOUSEBUTTONDOWN:
                    if (e.button.which == SDL_TOUCH_MOUSEID) break;
                    DBG("mouse down %d,%d", e.button.x, e.button.y);
                    pointer_down(to_px_x((float)e.button.x), to_px_y((float)e.button.y)); break;
                case SDL_MOUSEBUTTONUP: if (e.button.which != SDL_TOUCH_MOUSEID) pointer_up(); break;
                case SDL_FINGERDOWN: {
                    DBG("finger down %.3f,%.3f", e.tfinger.x, e.tfinger.y);
                    g_fingers[e.tfinger.fingerId] = {e.tfinger.x * outW, e.tfinger.y * outH};
                    if (g_fingers.size() == 2) {   // second finger: pinch to zoom, cancel the one-finger gesture
                        g_pinch = true; g_drag = g_dragging = c_drag = b_drag = false;
                        auto it = g_fingers.begin(); auto a = it->second; auto b = (++it)->second;
                        g_pinch_d0 = hypotf(a.first - b.first, a.second - b.second);
                    } else if (g_fingers.size() == 1 && !g_pinch) pointer_down((int)(e.tfinger.x * outW), (int)(e.tfinger.y * outH));
                    break;
                }
                case SDL_FINGERMOTION:
                    if (g_fingers.count(e.tfinger.fingerId)) g_fingers[e.tfinger.fingerId] = {e.tfinger.x * outW, e.tfinger.y * outH};
                    if (g_pinch) {
                        if (g_fingers.size() >= 2 && g_pinch_d0 > 10) {
                            auto it = g_fingers.begin(); auto a = it->second; auto b = (++it)->second;
                            float d = hypotf(a.first - b.first, a.second - b.second), ratio = d / g_pinch_d0;
                            if (ratio > 1.25f) { zoom(1); g_pinch_d0 = d; } else if (ratio < 0.8f) { zoom(-1); g_pinch_d0 = d; }
                        }
                    } else pointer_move((int)(e.tfinger.x * outW), (int)(e.tfinger.y * outH));
                    break;
                case SDL_FINGERUP:
                    g_fingers.erase(e.tfinger.fingerId);
                    if (g_pinch) { if (g_fingers.empty()) g_pinch = false; }   // swallow the lifts that end a pinch
                    else pointer_up();
                    break;
                case SDL_MOUSEMOTION:
                    if (e.motion.which != SDL_TOUCH_MOUSEID && (e.motion.state & SDL_BUTTON_LMASK)) pointer_move(to_px_x((float)e.motion.x), to_px_y((float)e.motion.y));
                    break;
                case SDL_TEXTINPUT: text_type(e.text.text); break;
                case SDL_KEYDOWN:
                    if (e.key.keysym.sym == SDLK_RETURN) { if (field_active >= 0 && g_fields[field_active].area) text_type("\n"); else if (field_active >= 0) field_enter(field_active); else { string u = normalize_input(addr); if (!u.empty()) navigate(u); } }
                    else if (e.key.keysym.sym == SDLK_BACKSPACE) text_bksp();
                    else if (e.key.keysym.sym == SDLK_ESCAPE) run = false;
                    else if (e.key.keysym.sym == SDLK_DOWN) { scroll_y += 80; clamp_scroll(); top_dirty = true; }
                    else if (e.key.keysym.sym == SDLK_UP) { scroll_y -= 80; clamp_scroll(); top_dirty = true; }
                    else if (e.key.keysym.sym == SDLK_TAB) move_focus(1);
                    else if (e.key.keysym.sym == SDLK_F1) open_focus();
                    break;
                case SDL_CONTROLLERDEVICEADDED:
                    if (e.cdevice.which < 8 && !pads[e.cdevice.which]) pads[e.cdevice.which] = SDL_GameControllerOpen(e.cdevice.which);
                    break;
                case SDL_CONTROLLERBUTTONDOWN:
                    DBG("pad button %d", e.cbutton.button);
                    if (chooser_on && e.cbutton.button != SDL_CONTROLLER_BUTTON_BACK) { chooser_pad(e.cbutton.button); break; }
                    if (e.cbutton.button == SDL_CONTROLLER_BUTTON_BACK) btn_select = true;
                    else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP) { if (book_mode) book_prev(); else dpad_up = true; }
                    else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN) { if (book_mode) book_next(); else dpad_down = true; }
                    else pad_button((SDL_GameControllerButton)e.cbutton.button);
                    break;
                case SDL_CONTROLLERBUTTONUP:
                    if (e.cbutton.button == SDL_CONTROLLER_BUTTON_BACK) btn_select = false;
                    else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP) dpad_up = false;
                    else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN) dpad_down = false;
                    break;
                case SDL_CONTROLLERAXISMOTION:
                    if (e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) axis_y = std::abs(e.caxis.value) > 8000 ? e.caxis.value : 0;
                    else if (e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX) axis_x = std::abs(e.caxis.value) > 8000 ? e.caxis.value : 0;
                    break;
            }
        }
        Uint32 now = SDL_GetTicks();
        float dt = std::min(0.1f, (now - last) / 1000.0f); last = now;
        float sy = (dpad_down ? 1.0f : 0.0f) - (dpad_up ? 1.0f : 0.0f) + axis_y / 32768.0f;
        if (book_mode && sy != 0) { g_bstack.clear(); book_need_snap = true; }
        if (sy != 0 || (!book_mode && axis_x != 0)) {
            scroll_y += (int)lroundf(sy * 900 * dt * (topP.h / 768.0f + 0.3f));
            scroll_x += (int)lroundf(axis_x / 32768.0f * 700 * dt);
            clamp_scroll(); top_dirty = true;
        }
        if ((std::fabs(fling_vy) > 30 || std::fabs(fling_vx) > 30) && !g_drag) {
            int oy = scroll_y, ox = scroll_x;
            scroll_y += (int)lroundf(fling_vy * dt); scroll_x += (int)lroundf(fling_vx * dt);
            clamp_scroll(); top_dirty = true;
            if (book_mode) g_bstack.clear();
            float k = powf(0.08f, dt); fling_vy *= k; fling_vx *= k;
            if (scroll_y == oy) fling_vy = 0;
            if (scroll_x == ox) fling_vx = 0;
        }
        if (book_mode && book_need_snap && !b_drag && sy == 0 && std::fabs(fling_vy) <= 30) {   // free scroll finished: start the page on a line
            scroll_y = snap_line(scroll_y); clamp_scroll(); book_need_snap = false; top_dirty = true;
            TLOG("book scroll %d", scroll_y);
        }
        if (bksp_held && now > bksp_next) { text_bksp(); bksp_next = now + 70; }
        if (msg_until && now > msg_until) { msg_until = 0; bot_dirty = true; }
        take_result();
        if (g_js_page && !loading && !chooser_on) {
            g_js_page->gen = g_gen.load();
            { static int lb_last_scroll = -99999; static size_t lb_last_nrects = 0; static JsPage* lb_last_rect_page = nullptr;
              if (g_js_page != lb_last_rect_page || scroll_y != lb_last_scroll || g_js_rects.size() != lb_last_nrects) {
                  lb_last_rect_page = g_js_page;
                  lb_last_scroll = scroll_y; lb_last_nrects = g_js_rects.size();
                  js_push_rects(g_js_page, g_js_rects, scroll_y, topP.h);
                  { string h9, n9, t9; js_collect_state(g_js_page, h9, n9, t9); if (!n9.empty()) { string d9 = resolve_url(cur_final, n9); if (d9 != cur_final) navigate(d9); } else if (!h9.empty()) { LOG("lb59 push-collect rerender html=%zu scroll=%d", h9.size(), scroll_y); js_rerender_from_html(h9, t9); } } // 59
              } }
            js_apply_scroll_req();
            js_clear_state(g_js_page);
            bool lb_pump_ran = false; if (!loading) lb_pump_ran = js_drain_jobs(g_js_page); // 59
            if (!loading && js_pump_due(g_js_page)) lb_pump_ran = true; // 59
            // Automatic re-renders (the page changed itself: timers, loading more, animations) are throttled. A page that keeps
            // growing could otherwise serialize and re-lay-out back to back forever, starving input and cancelling its own jobs.
            static bool rr_pending = false, rr_was_loading = false; static long long rr_last_end = 0, rr_last_cost = 0, rr_input_seen = -1; static int rr_auto = 0;
            if (rr_was_loading && !loading && g_rr_post_ms) { rr_last_end = now_ms(); rr_last_cost = rr_last_end - g_rr_post_ms; g_rr_post_ms = 0; }
            rr_was_loading = loading;
            static long long rr_reset_ms = 0;
            if (g_input_events != rr_input_seen) { rr_input_seen = g_input_events; if (now_ms() - rr_reset_ms > 15000) { rr_reset_ms = now_ms(); rr_auto = 0; } }   // the reader did something: allow more (but not on every scroll drag)
            if (lb_pump_ran) rr_pending = true;
            if (rr_pending && !loading) {
                long long gap = std::max<long long>(2500, 3 * rr_last_cost);
                if (now_ms() - rr_last_end >= gap && rr_auto < 6) {
                    rr_pending = false;
                    { JSValue gg = JS_GetGlobalObject(g_js_page->ctx); JS_SetPropertyStr(g_js_page->ctx, gg, "__LB_DIRTY__", JS_NewInt32(g_js_page->ctx, 1)); JS_FreeValue(g_js_page->ctx, gg); }   // the per-frame clear above must not lose a change we deferred
                    string html, nav, ttl; js_collect_state(g_js_page, html, nav, ttl);
                    if (!nav.empty()) { string dest = resolve_url(cur_final, nav); if (dest != cur_final) navigate(dest); }
                    else if (!html.empty()) { if (js_rerender_from_html(html, ttl)) rr_auto++; }
                } else if (rr_auto >= 6 && lb_pump_ran) {
                    static long long last_note = 0; if (now_ms() - last_note > 15000) { last_note = now_ms(); LOG("[js] page keeps changing by itself: holding further automatic re-renders until the reader interacts"); }
                }
            }
        }
        if (tap_i < taps.size() && doc && !loading && tap_wait-- <= 0) {
            string t = taps[tap_i++];
            if (t.rfind("a:", 0) == 0) {   // test hook: tap the first link whose address contains the text after "a:"
                string sub = t.substr(2); t = "w";
                for (size_t i = 0; i < links.size(); i++) if (links[i].href.find(sub) != string::npos) { t = "l:" + std::to_string(i); break; }
            }
            if (t.rfind("k:", 0) == 0) { for (auto& k : (kb_overlay() ? okeys : keys)) if (k.k.label == t.substr(2)) { pointer_down(k.r.x + k.r.w / 2, k.r.y + k.r.h / 2); pointer_up(); break; } }
            else if (t.rfind("b:", 0) == 0) {
                if (book_mode) { for (auto& b : bbtns) if (b.label == t.substr(2)) { int sx, sy; virt_to_dev(ktouch(), b.r.x + b.r.w / 2, b.r.y + b.r.h / 2, sx, sy); pointer_down(sx, sy); pointer_up(); break; } }
                else for (auto& b : (touch_mode ? tbtns : btns)) if (b.label == t.substr(2)) { pointer_down(b.r.x + 5, b.r.y + 5); pointer_up(); break; }
            }
            else if (t == "o") open_focus();
            else if (t.rfind("c:", 0) == 0) chooser_pick(atoi(t.c_str() + 2));
            else if (t == "n") move_focus(1);
            else if (t.rfind("l:", 0) == 0) {
                size_t i = (size_t)atoi(t.c_str() + 2);
                if (i < links.size()) {
                    focus_link = (int)i; ensure_focus_visible(); top_dirty = true;   // like a user scrolling the link into view
                    auto& r = links[i].r; int sx, sy;
                    if (book_mode) {
                        auto g = bgeo(); int e0 = book_break(scroll_y), cy = r.y + r.h / 2, pg = cy < e0 ? 0 : 1, ys = pg == 0 ? scroll_y : e0;
                        virt_to_dev(pg, g.M + r.x + r.w / 2, g.M + cy - ys, sx, sy);
                    } else page_to_screen(r.x + r.w / 2 - scroll_x, r.y + r.h / 2 - scroll_y, sx, sy);
                    pointer_down(sx, sy); pointer_up();
                }
            }
            else if (t.rfind("v:", 0) == 0) {   // book: vertical drag on the touch page by N page pixels (negative = finger up)
                auto g = bgeo(); int n = atoi(t.c_str() + 2), a, b, c, d2;
                virt_to_dev(ktouch(), g.PWv / 2, g.PHv / 2 - n / 2, a, b);
                virt_to_dev(ktouch(), g.PWv / 2, g.PHv / 2 + n / 2, c, d2);
                pointer_down(a, b); pointer_move((a + c) / 2, (b + d2) / 2); pointer_move(c, d2); b_lt = SDL_GetTicks() - 1000; pointer_up();
            }
            else if (t == "s:L" || t == "s:R") {   // book swipe: left = next spread
                auto g = bgeo(); int a, b, c, d2;
                int dir = t == "s:L" ? -1 : 1;
                virt_to_dev(ktouch(), g.PWv / 2 - dir * 150, g.PHv / 2, a, b);
                virt_to_dev(ktouch(), g.PWv / 2 + dir * 150, g.PHv / 2, c, d2);
                pointer_down(a, b); pointer_move((a + c) / 2, (b + d2) / 2); pointer_move(c, d2); pointer_up();
            }
            else if (t.rfind("d:", 0) == 0) { int d = atoi(t.c_str() + 2), cx = physTouch.x + physTouch.w / 2, cy = physTouch.y + (physTouch.h - (int)(64 * U)) / 2; pointer_down(cx, cy); for (int i = 1; i <= 10; i++) pointer_move(cx, cy + d * i / 10); g_lt = 0; pointer_up(); }
            tap_wait = t == "w" ? 20 : 2;
        }
        if (loading) {
            static Uint32 t = 0; static int lastp = -1;
            if (now - t > 300) { t = now; bot_dirty = true; }
            if (g_pct.load() != lastp) { lastp = g_pct.load(); top_dirty = true; }   // the bar over the page moves
        }
        present();
        if (want_shot) {
            want_shot = false;
            string path = g_dir + "/shot-" + std::to_string((unsigned)SDL_GetTicks()) + ".bmp";
            SDL_Surface* ss = SDL_CreateRGBSurfaceFrom(FB.px.data(), FB.w, FB.h, 32, FB.w * 4, 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000);
            if (ss && SDL_SaveBMP(ss, path.c_str()) == 0) say("Saved " + path);
            else say("Screenshot failed");
            if (ss) SDL_FreeSurface(ss);
            LOG("screenshot saved to %s", path.c_str());
        }
        if (shot && getenv("BR_SHOT_AT_PCT") && loading && g_pct.load() >= atoi(getenv("BR_SHOT_AT_PCT"))) {
            draw_top(); draw_bottom();
            SDL_Surface* sf2 = SDL_CreateRGBSurfaceFrom(FB.px.data(), FB.w, FB.h, 32, FB.w * 4, 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000);
            SDL_SaveBMP(sf2, shot); SDL_FreeSurface(sf2);
            LOG("screenshot while loading at %d%%", g_pct.load()); run = false;
        }
        if (shot && doc && !loading && tap_i >= taps.size() && ++shot_frames >= 8) {
            SDL_Surface* s = SDL_CreateRGBSurfaceFrom(FB.px.data(), FB.w, FB.h, 32, FB.w * 4, 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000);
            SDL_SaveBMP(s, shot); SDL_FreeSurface(s);
            LOG("screenshot saved to %s", shot);
            run = false;
        }
        SDL_Delay(loading ? 30 : 16);
    }
    {
        std::lock_guard<std::mutex> lk(g_jobmx);
        g_quit = true; g_gen++;
        g_jobcv.notify_all();
    }
    js_destroy_active();
    worker.join();
    SDL_Quit();
    _exit(0);   // skip static destructors (litehtml documents hold font pointers owned by the container)
}
