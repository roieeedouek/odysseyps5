// System library applets Odyssey can start: on the Switch these calls launch an applet and wait for it to close;
// our am service has no applets, so they would wait forever. Answered here as if the player closed them at once.
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#define strncasecmp_ascii _strnicmp
#else
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#define strncasecmp_ascii strncasecmp
#endif

#include "../hle.h"
#include "../paths.h"
#include "manual_http.h"

void menu_notice_run(const char *title, const char *text);  // runtime/ui/menu.mm

static bool is_regular_file(const char *path) {
#ifdef _WIN32
    wchar_t w[1400];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 1400)) return false;
    DWORD attr = GetFileAttributesW(w);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static bool has_html_ext(const char *s) {
    size_t n = strlen(s);
    if (n >= 5 && !strncasecmp_ascii(s + n - 5, ".html", 5)) return true;
    if (n >= 4 && !strncasecmp_ascii(s + n - 4, ".htm", 4)) return true;
    return false;
}

static bool safe_rel_html_path(const char *s) {
    if (!s || !*s || s[0] == '/' || strstr(s, "..") || !has_html_ext(s)) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p >= 0x7f || *p == '\\' || *p == ':' || *p == '"' || *p == '\'' || *p == '<' || *p == '>')
            return false;
    }
    return true;
}

static bool safe_url_suffix(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (isalnum(c) || strchr("-_.~!$&'()*+,;=/?#@%", c)) continue;
        return false;
    }
    return true;
}

static bool build_file_url(const char *abs_path, const char *suffix, char *out, size_t out_sz) {
    size_t pos = 0;
    const char *prefix = (abs_path[0] == '/') ? "file://" : "file:///";
    size_t plen = strlen(prefix);
    if (plen >= out_sz) return false;
    memcpy(out, prefix, plen);
    pos = plen;
    for (size_t i = 0; abs_path[i]; i++) {
        unsigned char c = (unsigned char)abs_path[i];
        if (c == '\\') c = '/';
        bool drive_colon = (c == ':' && i == 1);
        if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~' || drive_colon) {
            if (pos + 1 >= out_sz) return false;
            out[pos++] = (char)c;
        } else {
            if (pos + 3 >= out_sz) return false;
            snprintf(out + pos, 4, "%%%02X", c);
            pos += 3;
        }
    }
    if (suffix && *suffix) {
        size_t slen = strlen(suffix);
        if (pos + slen >= out_sz) return false;
        memcpy(out + pos, suffix, slen);
        pos += slen;
    }
    out[pos] = 0;
    return true;
}

static bool open_url_in_browser(const char *url) {
    if (getenv("ODYSSEY_NO_BROWSER")) return true;  // (tests: the address is in the log)
#ifdef _WIN32
    wchar_t wurl[2048];
    if (!MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, 2048)) return false;
    return (INT_PTR)ShellExecuteW(NULL, L"open", wurl, NULL, NULL, SW_SHOWNORMAL) > 32;
#elif defined(__PROSPERO__)
    (void)url;  // (the console has no web browser to hand a page to, and a title can't fork / exec one)
    return false;
#else
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
#ifdef __APPLE__
        execlp("open", "open", url, (char *)NULL);
#else
        execlp("xdg-open", "xdg-open", url, (char *)NULL);
#endif
        _exit(127);
    }
    return true;
#endif
}

// nn::web::ShowOfflineHtmlPage(OfflineHtmlPageReturnValue *out, const ShowOfflineHtmlPageArg &arg) -> nn::Result
// (an offline HTML page; StageScene polls rs::isExistRequestShowHtmlViewer). Odyssey's Action Guide (pause menu) is
// one: a page of the game's HTML manual (HtmlDocument NCA), extracted to extracted/manual/ during Setup (#157) and
// opened here in the OS web browser. The return value: the exit reason (u32: 1 = closed with the back button, 3 = a page
// led to an address outside the guide), at +8 that address, at +0x1008 its size. The guide's Assist Mode button leads to
// http://localhost/ChangeMode, which StageSceneStatePauseMenu::exeStartHelp compares.
HLE_FUNC("_ZN2nn3web19ShowOfflineHtmlPageEPNS0_26OfflineHtmlPageReturnValueERKNS0_22ShowOfflineHtmlPageArgE", web_show_offline) {
#ifdef __PROSPERO__
    // The Action Guide is an HTML manual the desktop ports open in the OS web browser (a local http server + xdg-open /
    // ShellExecute). A PS5 title has neither a browser nor a way to start one: tell the player and report the applet
    // as closed with the back button, as if they had left it at once.
    LOG("[applet] web: offline HTML page requested (lr %llx) - not available on PS5\n", (unsigned long long)c->x[30]);
    menu_notice_run("Action Guide not available",
                    "The Action Guide is an HTML manual that opens in a web browser, and the PS5 version has no web "
                    "browser to show it in. Close this message to return to the game.");
    if (c->x[0]) *(uint64_t *)(uintptr_t)c->x[0] = 1;  // (OfflineHtmlPageReturnValue: closed with the back button)
    c->x[0] = 0;
    return;
#endif
    // Parse ShowOfflineHtmlPageArg TLV stream: 8-byte header, then {u16 type, u16 size, u32 pad, data[size]}.
    // Type 0x0001 is DocumentPath; fall back to the first printable string entry if absent.
    const uint8_t *arg = (const uint8_t *)(uintptr_t)c->x[1];
    char page[512] = "", fallback[512] = "";
    for (size_t o = 8; arg && o + 8 <= 0x2000;) {
        uint16_t type = 0, size = 0;
        memcpy(&type, arg + o, 2);
        memcpy(&size, arg + o + 2, 2);
        if (!size || o + 8 + size > 0x2000) break;
        const char *s = (const char *)arg + o + 8;
        size_t n = strnlen(s, size);
        bool text = n >= 3 && n < size;
        for (size_t i = 0; text && i < n; i++) text = s[i] >= 0x20 && s[i] < 0x7f;
        if (text) {
            if (type == 1 && !page[0]) snprintf(page, sizeof page, "%s", s);
            else if (!fallback[0]) snprintf(fallback, sizeof fallback, "%s", s);
        }
        o += 8 + size;
    }
    if (!page[0] && fallback[0]) snprintf(page, sizeof page, "%s", fallback);

    // Split page into relative HTML path + optional ?query#fragment suffix.
    char rel[512] = "", suffix[256] = "";
    const char *pstart = page;
    while (*pstart == '/') pstart++;
    const char *sep = strpbrk(pstart, "?#");
    if (sep) {
        size_t rlen = (size_t)(sep - pstart);
        if (rlen >= sizeof rel) rlen = sizeof rel - 1;
        memcpy(rel, pstart, rlen);
        rel[rlen] = 0;
        snprintf(suffix, sizeof suffix, "%s", sep);
        if (!safe_url_suffix(suffix)) suffix[0] = 0;
    } else {
        snprintf(rel, sizeof rel, "%s", pstart);
    }

    const char *root = rt_data_root();
    char resolved[1400] = "";
    if (root && *root) {
        char cand[1400];
        if (safe_rel_html_path(rel)) {
            snprintf(cand, sizeof cand, "%s/extracted/manual/%s", root, rel);
            if (is_regular_file(cand)) snprintf(resolved, sizeof resolved, "%s", cand);
            else {
                snprintf(cand, sizeof cand, "%s/extracted/manual/html-document/%s", root, rel);
                if (is_regular_file(cand)) snprintf(resolved, sizeof resolved, "%s", cand);
            }
        }
        if (!resolved[0]) {
            static const char *const defaults[] = {
                "html-document/htmlcontents.htdocs/html/USen/index.html",  // (a language the guide doesn't have)
            };
            for (size_t i = 0; i < sizeof defaults / sizeof *defaults && !resolved[0]; i++) {
                snprintf(cand, sizeof cand, "%s/extracted/manual/%s", root, defaults[i]);
                if (is_regular_file(cand)) snprintf(resolved, sizeof resolved, "%s", cand);
            }
        }
    }

    // Served over http://127.0.0.1 (runtime/hle/manual_http.c): from a file:// URL the guide's sub-pages don't load.
    // The file URL only when the server can't run.
    char url[2048] = "";
    bool mode_change = false;
    if (resolved[0]) {
        char mroot[1400];
        snprintf(mroot, sizeof mroot, "%s/extracted/manual/", root);
        size_t ml = strlen(mroot);
        int port = !strncmp(resolved, mroot, ml) ? manual_http_start(mroot) : 0;
        if (port) {
            int pos = snprintf(url, sizeof url, "http://127.0.0.1:%d/", port);
            for (const unsigned char *p = (const unsigned char *)resolved + ml; *p && pos + 4 < (int)sizeof url; p++)
                pos += isalnum(*p) || strchr("/-_.~", *p) ? snprintf(url + pos, sizeof url - pos, "%c", *p)
                                                          : snprintf(url + pos, sizeof url - pos, "%%%02X", *p);
            if (pos + strlen(suffix) + 1 < sizeof url) strcat(url, suffix);
            else url[0] = 0;
        }
    }
    if (resolved[0] && (url[0] || build_file_url(resolved, suffix, url, sizeof url)) && open_url_in_browser(url)) {
        LOG("[applet] web: opened offline HTML page %s -> %s (lr %llx)\n",
            page[0] ? page : "(default)", url, (unsigned long long)c->x[30]);
        menu_notice_run("Action Guide opened",
                        "The Action Guide was opened in your web browser. Close this message when you are ready to "
                        "return to the game.");
        mode_change = manual_http_take_mode_change();
    } else {
        LOG("[applet] web: offline HTML page %s requested (lr %llx) - manual not found in extracted/manual/\n",
            page[0] ? page : "(?)", (unsigned long long)c->x[30]);
        menu_notice_run("Action Guide not installed",
                        "The Action Guide comes out of your game file and isn't added yet. Add it from this menu: "
                        "System > Action Guide > Add the Action Guide, then choose your game file. Only the guide is "
                        "added; nothing else changes.");
    }
    if (c->x[0]) {
        uint8_t *ret = (uint8_t *)(uintptr_t)c->x[0];
        static const char mode_url[] = "http://localhost/ChangeMode";
        *(uint64_t *)ret = mode_change ? 3 : 1;
        if (mode_change) {
            LOG("[applet] web: the guide's Assist Mode button\n");
            memcpy(ret + 8, mode_url, sizeof mode_url);
            *(uint64_t *)(ret + 0x1008) = sizeof mode_url;
        }
    }
    c->x[0] = 0;
}

// nn::err::ShowError(nn::Result): the error applet (a message box on the Switch). Logged; the game goes on.
HLE_FUNC("_ZN2nn3err9ShowErrorENS_6ResultE", err_show_error) {
    uint32_t r = (uint32_t)c->x[0];
    LOG("[applet] error applet: result %#x (module %u, description %u, lr %llx)\n", r, r & 0x1ff, (r >> 9) & 0x1fff,
        (unsigned long long)c->x[30]);
}
