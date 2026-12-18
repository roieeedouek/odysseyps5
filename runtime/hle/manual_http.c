// The Action Guide's pages over http://127.0.0.1 (#157). Opened as file:// URLs, the guide's first page showed but its
// sub-pages didn't: browsers refuse a page's scripts reading other local files, which the guide's pages do. So the
// pages are served by this small server instead: started the first time the guide is opened, on a port the OS picks,
// listening on 127.0.0.1 only (nothing outside this PC can reach it), answering GET / HEAD for files under one folder
// (extracted/manual) and nothing else: no "..", no folder listings, no other host names (a page on another site can't
// borrow it through DNS tricks: the Host header must be 127.0.0.1:<port> or localhost:<port>).
#include <ctype.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define SOCK_BAD INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <strings.h>
#include <sys/time.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_BAD (-1)
#define closesocket close
#endif

#include "../hle.h"
#include "../utf8file.h"
#include "manual_http.h"

static char g_root[1200];  // the folder served (extracted/manual), '/' separators
static int g_port;          // 0: not running
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

// The guide was made for the Switch's own browser: its script calls window.nx (play reports, the footer's buttons, the
// close), which no PC browser has - it stopped at the first call, so the menu's entries lit up but opened nothing. This
// script, put first into every page served (the files stay as they are), stands in for it: Esc / Backspace / the right
// mouse button = B, the page arrows can be clicked, the page is as large as the window, and the address' fields
// (players, moves, captures, mode) are filled in when they're missing. Assist Mode's button tells the game through
// /__sopr/change-mode; the header keeps other sites' pages from calling it.
static const char k_guide_js[] =
    "(function () {\n"
    "  var keys = {};\n"
    "  function press(k) { if (keys[k]) keys[k](); }\n"
    "  function say(t) {\n"
    "    document.body.innerHTML = '<p style=\"color:#fff;font:24px sans-serif;text-align:center;margin-top:300px\"></p>';\n"
    "    document.body.style.backgroundColor = '#000';\n"
    "    document.body.firstChild.textContent = t;\n"
    "  }\n"
    "  window.nx = {\n"
    "    playReport: {setCounterSetIdentifier: function () {}, incrementCounter: function () {}},\n"
    "    footer: {setAssign: function (k, l, f) { keys[k] = f; }, unsetAssign: function (k) { delete keys[k]; }},\n"
    "    endApplet: function () { window.close(); say('You can close this page and go back to the game.'); }\n"
    "  };\n"
    "  if (location.href.split('?').length < 6)\n"
    "    location.replace(location.href.split(/[?#]/)[0] + '?0?111?111111111111111111111111?0?1');\n"
    "  function fit() {\n"
    "    document.documentElement.style.zoom = Math.min(innerWidth / 1280, innerHeight / 720);\n"
    "  }\n"
    "  addEventListener('keydown', function (e) {\n"
    "    if (e.key === 'Escape' || e.key === 'Backspace') { e.preventDefault(); e.stopPropagation(); press('B'); }\n"
    "  }, true);\n"
    "  addEventListener('contextmenu', function (e) { e.preventDefault(); press('B'); });\n"
    "  addEventListener('mousedown', function (e) { if (!e.target.closest('a')) e.preventDefault(); }, true);\n"
    "  addEventListener('click', function (e) {\n"
    "    if (e.target.closest('.left-arrow')) press('L');\n"
    "    else if (e.target.closest('.right-arrow')) press('R');\n"
    "    else if (e.target.closest('.footer-B, .footer-back')) press('B');\n"
    "  });\n"
    "  addEventListener('resize', fit);\n"
    // (the fonts ask for double line spacing, which the Switch's browser leaves out: the titles sat half under the bar)
    "  function style() {\n"
    "    var css = 'a:focus{outline:none}';\n"
    "    for (var s of document.styleSheets) for (var r of s.cssRules) if (r instanceof CSSFontFaceRule)\n"
    "      css += r.cssText.replace(/url\\(\"([^\"]+)\"\\)/g, (function (s) { return function (m, u) {\n"
    "        return 'url(\"' + new URL(u, s.href || location.href).href + '\")'; }; })(s)).replace(/\\}\\s*$/, 'line-gap-override:0%}');\n"
    "    var e = document.createElement('style');\n"
    "    e.textContent = css;\n"
    "    document.head.appendChild(e);\n"
    "  }\n"
    "  addEventListener('load', function () {\n"
    "    fit();\n"
    "    try { style(); } catch (e) {}\n"
    "    var select = window.menuSelect;\n"
    "    if (select) window.menuSelect = function (e) {\n"
    "      if (e.id !== 'toModeChange') return select(e);\n"
    "      fetch('/__sopr/change-mode', {headers: {'X-Guide': '1'}}).then(function (r) {\n"
    "        say(r.ok ? 'Go back to the game to choose the mode.' : 'The game is no longer waiting for the guide.');\n"
    "      });\n"
    "    };\n"
    "    setTimeout(function () {\n"
    "      var first = document.getElementById('toController');\n"
    "      if (first && document.activeElement === document.body) first.focus();\n"
    "    }, 1100);\n"
    "  });\n"
    "})();\n";
static const char k_guide_tag[] = "<script src=\"/__sopr/guide.js\"></script>";
static bool g_mode_wait, g_mode_change;  // (g_lock) the game waits for the guide to close; its Assist Mode button pressed

static const char *content_type(const char *path) {
    static const struct { const char *ext, *type; } types[] = {
        {".html", "text/html; charset=utf-8"}, {".htm", "text/html; charset=utf-8"}, {".css", "text/css"},
        {".js", "text/javascript"}, {".json", "application/json"}, {".png", "image/png"}, {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"}, {".gif", "image/gif"}, {".svg", "image/svg+xml"}, {".webp", "image/webp"},
        {".bmp", "image/bmp"}, {".ico", "image/x-icon"}, {".woff", "font/woff"}, {".woff2", "font/woff2"},
        {".ttf", "font/ttf"}, {".otf", "font/otf"}, {".mp4", "video/mp4"}, {".webm", "video/webm"},
        {".mp3", "audio/mpeg"}, {".ogg", "audio/ogg"}, {".txt", "text/plain; charset=utf-8"}, {".xml", "text/xml"},
    };
    const char *dot = strrchr(path, '.');
    if (dot && !strchr(dot, '/'))
        for (size_t i = 0; i < sizeof types / sizeof *types; i++)
            if (!strcasecmp(dot, types[i].ext)) return types[i].type;
    return "application/octet-stream";
}

static int hexval(int c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// The request target ("/a/b.html?x#y") -> a relative path inside the root, %XX decoded. False: not a file we serve.
static bool target_to_rel(const char *t, char *rel, size_t n) {
    if (*t != '/') return false;
    size_t o = 0;
    for (const char *p = t + 1; *p && *p != '?' && *p != '#'; p++) {
        int c = (unsigned char)*p;
        if (c == '%') {
            int h = hexval(p[1]), l = h < 0 ? -1 : hexval(p[2]);
            if (l < 0) return false;
            c = h * 16 + l, p += 2;
        }
        if (c < 0x20 || c == 0x7f || c == '\\' || c == ':') return false;
        if (o + 1 >= n) return false;
        rel[o++] = (char)c;
    }
    rel[o] = 0;
    if (!o || rel[o - 1] == '/') {  // a folder: its index.html
        if (o + 11 >= n) return false;
        memcpy(rel + o, "index.html", 11);
    }
    // no "..", "." or empty parts
    for (const char *s = rel; *s;) {
        const char *e = strchr(s, '/');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        if (!len || (len == 1 && s[0] == '.') || (len == 2 && s[0] == '.' && s[1] == '.')) return false;
        s += len + (e ? 1 : 0);
    }
    return true;
}

static void send_all(sock_t s, const char *b, size_t n) {
    while (n) {
        int k = send(s, b, (int)(n > 65536 ? 65536 : n), 0);
        if (k <= 0) return;
        b += k, n -= (size_t)k;
    }
}

static void reply_status(sock_t s, const char *status) {
    char h[256];
    int n = snprintf(h, sizeof h, "HTTP/1.1 %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     status, strlen(status), status);
    send_all(s, h, (size_t)n);
}

static bool host_ok(const char *req, int port) {
    const char *h = req;
    while ((h = strchr(h, '\n'))) {
        h++;
        if (!strncasecmp(h, "Host:", 5)) {
            h += 5;
            while (*h == ' ' || *h == '\t') h++;
            size_t len = strcspn(h, "\r\n");
            while (len && (h[len - 1] == ' ' || h[len - 1] == '\t')) len--;
            char a[64], b[64];
            snprintf(a, sizeof a, "127.0.0.1:%d", port), snprintf(b, sizeof b, "localhost:%d", port);
            return (len == strlen(a) && !strncasecmp(h, a, len)) || (len == strlen(b) && !strncasecmp(h, b, len));
        }
    }
    return false;
}

static void reply_body(sock_t c, const char *type, const char *a, size_t an, const char *b, size_t bn, const char *d, size_t dn, bool head) {
    char h[512];
    int n = snprintf(h, sizeof h,
                     "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-cache\r\n"
                     "X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n", type, an + bn + dn);
    send_all(c, h, (size_t)n);
    if (head) return;
    send_all(c, a, an), send_all(c, b, bn), send_all(c, d, dn);
}

static void serve_one(sock_t c, int port) {
    char req[8192];
    size_t got = 0;
    while (got + 1 < sizeof req) {  // up to the end of the headers
        int k = recv(c, req + got, (int)(sizeof req - 1 - got), 0);
        if (k <= 0) break;
        got += (size_t)k, req[got] = 0;
        if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n")) break;
    }
    req[got] = 0;
    char method[8] = "", target[2048] = "";
    if (sscanf(req, "%7s %2047s", method, target) != 2) return;
    bool head = !strcmp(method, "HEAD");
    if (!head && strcmp(method, "GET")) { reply_status(c, "405 Method Not Allowed"); return; }
    if (!host_ok(req, port)) { reply_status(c, "403 Forbidden"); return; }
    if (!strcmp(target, "/__sopr/guide.js")) {
        reply_body(c, "text/javascript", k_guide_js, sizeof k_guide_js - 1, NULL, 0, NULL, 0, head);
        return;
    }
    if (!strcmp(target, "/__sopr/change-mode")) {
        pthread_mutex_lock(&g_lock);
        bool ok = false;
        for (char *q = req; *q && !ok; q++) ok = g_mode_wait && !head && !strncasecmp(q, "\nX-Guide: 1", 11);
        if (ok) g_mode_change = true, g_mode_wait = false;
        pthread_mutex_unlock(&g_lock);
        extern void menu_notice_close(void);
        if (ok) menu_notice_close();
        reply_status(c, ok ? "200 OK" : "403 Forbidden");
        return;
    }
    char rel[1024], path[2300];
    if (!target_to_rel(target, rel, sizeof rel)) { reply_status(c, "404 Not Found"); return; }
    pthread_mutex_lock(&g_lock);
    snprintf(path, sizeof path, "%s/%s", g_root, rel);
    pthread_mutex_unlock(&g_lock);
    FILE *f = rt_fopen_utf8(path, "rb");
    if (!f) { reply_status(c, "404 Not Found"); return; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); reply_status(c, "404 Not Found"); return; }
    long size = ftell(f);
    if (size < 0) { fclose(f); reply_status(c, "404 Not Found"); return; }  // (a folder on some systems)
    fseek(f, 0, SEEK_SET);
    const char *type = content_type(rel);
    if (!strncmp(type, "text/html", 9) && size < (8 << 20)) {  // a page: the script above goes right after <head>
        char *t = malloc((size_t)size + 1);
        size_t k = t ? fread(t, 1, (size_t)size, f) : 0;
        if (t) t[k] = 0;
        char *at = t ? strstr(t, "<head>") : NULL;
        if (at) {
            size_t before = (size_t)(at - t) + 6;
            reply_body(c, type, t, before, k_guide_tag, sizeof k_guide_tag - 1, t + before, k - before, head);
        }
        free(t);
        if (at) { fclose(f); return; }
        fseek(f, 0, SEEK_SET);
    }
    char h[512];
    int n = snprintf(h, sizeof h,
                     "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %ld\r\nCache-Control: no-cache\r\n"
                     "X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n",
                     type, size);
    send_all(c, h, (size_t)n);
    if (!head) {
        char buf[65536];
        size_t k;
        while ((k = fread(buf, 1, sizeof buf, f)) > 0) send_all(c, buf, k);
    }
    fclose(f);
}

static void *server_thread(void *arg) {
    sock_t ls = (sock_t)(intptr_t)arg;
    int port = g_port;
    for (;;) {
        sock_t c = accept(ls, NULL, NULL);
        if (c == SOCK_BAD) continue;
#ifdef _WIN32
        DWORD tmo = 3000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tmo, sizeof tmo);
#else
        struct timeval tmo = {3, 0};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof tmo);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tmo, sizeof tmo);
#endif
        serve_one(c, port);
#ifdef _WIN32
        shutdown(c, SD_SEND);
#else
        shutdown(c, SHUT_WR);
#endif
        closesocket(c);
    }
    return NULL;
}

bool manual_http_take_mode_change(void) {
    pthread_mutex_lock(&g_lock);
    bool r = g_mode_change;
    g_mode_change = g_mode_wait = false;
    pthread_mutex_unlock(&g_lock);
    return r;
}

int manual_http_start(const char *root) {
    pthread_mutex_lock(&g_lock);
    g_mode_change = false, g_mode_wait = true;
    snprintf(g_root, sizeof g_root, "%s", root);
    for (char *p = g_root; *p; p++) if (*p == '\\') *p = '/';
    size_t n = strlen(g_root);
    while (n > 1 && g_root[n - 1] == '/') g_root[--n] = 0;
    int port = g_port;
    pthread_mutex_unlock(&g_lock);
    if (port) return port;
#ifdef _WIN32
    WSADATA d;
    if (WSAStartup(MAKEWORD(2, 2), &d) != 0) return 0;
#endif
    sock_t ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == SOCK_BAD) return 0;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;  // (the OS picks a free port)
    socklen_t al = sizeof a;
    if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 16) != 0 ||
        getsockname(ls, (struct sockaddr *)&a, &al) != 0) {
        closesocket(ls);
        return 0;
    }
    port = ntohs(a.sin_port);
    pthread_mutex_lock(&g_lock);
    g_port = port;
    pthread_mutex_unlock(&g_lock);
    pthread_t t;
    if (pthread_create(&t, NULL, server_thread, (void *)(intptr_t)ls) != 0) {
        closesocket(ls);
        pthread_mutex_lock(&g_lock);
        g_port = 0;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    pthread_detach(t);
    LOG("[applet] web: Action Guide served on http://127.0.0.1:%d/ from %s\n", port, root);
    return port;
}
