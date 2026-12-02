/* Discord Rich Presence over the Discord app's local IPC (the user's 2026-12-02): "Playing OpenTM2" with what this
 * player is doing, and a Join button on their profile for a server they are in (Discord gives the joining friend's game
 * the join text, ACTIVITY_JOIN). The protocol is the one the Discord app serves to every game: frames of [opcode u32,
 * length u32, JSON] on the pipe \\.\pipe\discord-ipc-N (Windows) or the socket discord-ipc-N in the runtime folder
 * (Linux, Mac); a handshake (opcode 0) with the game's Application ID, then commands (opcode 1). A worker thread does the
 * talking (connecting can wait on a busy pipe): the game only hands it the activity and takes the joins. */
#include "discord.h"
#include "../settings.h"
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
extern char **environ;
#endif

#ifndef DISCORD_APP_ID
#define DISCORD_APP_ID "1577704242943365230" /* (the OpenTM2 application's id, from the Discord Developer Portal) */
#endif

typedef struct {
    char details[128], state[128], party[64], join[160];
    int size, max;
    int64_t start;
    int off; /* (the setting turned off: the status cleared) */
} Activity;

static SDL_Mutex *mu;
static SDL_Thread *worker;
static SDL_AtomicInt quit;
static Activity want;         /* (the game's, under mu) */
static int want_gen;          /* (each change) */
static char join_got[160];    /* (a Join from Discord, under mu) */
static int logged_state = -1; /* (connected or not, logged once each way) */

static const char *app_id(void)
{
    static char id[32];
    if (!id[0]) {
        const char *e = getenv("TM2PC_DISCORD_APP_ID"); /* (tests, a test application) */
        snprintf(id, sizeof id, "%s", e && e[0] ? e : settings_discord_app_id[0] ? settings_discord_app_id : DISCORD_APP_ID);
    }
    return id;
}

/* ---- the connection ---- */
#ifdef _WIN32
typedef HANDLE Conn;
#define NO_CONN INVALID_HANDLE_VALUE
static Conn conn_open(void)
{
    for (int i = 0; i < 10; i++) {
        char name[64];
        snprintf(name, sizeof name, "\\\\.\\pipe\\discord-ipc-%d", i);
        HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) return h;
    }
    return NO_CONN;
}
static void conn_close(Conn c) { if (c != NO_CONN) CloseHandle(c); }
static int conn_write(Conn c, const void *p, int n)
{
    DWORD w = 0;
    return WriteFile(c, p, (DWORD)n, &w, NULL) && (int)w == n;
}
static int conn_avail(Conn c) /* bytes waiting (-1: closed) */
{
    DWORD a = 0;
    if (!PeekNamedPipe(c, NULL, 0, NULL, &a, NULL)) return -1;
    return (int)a;
}
static int conn_read(Conn c, void *p, int n)
{
    DWORD r = 0;
    int got = 0;
    while (got < n) {
        if (!ReadFile(c, (char *)p + got, (DWORD)(n - got), &r, NULL) || !r) return 0;
        got += (int)r;
    }
    return 1;
}
#else
typedef int Conn;
#define NO_CONN (-1)
static Conn conn_open(void)
{
    const char *dirs[4] = {getenv("XDG_RUNTIME_DIR"), getenv("TMPDIR"), getenv("TMP"), "/tmp"};
    /* (Linux: Discord's Flatpak and Snap packages, and Vesktop's Flatpak, keep the socket in a folder of their own
     * under the runtime folder) */
    static const char *const sub[] = {"", "app/com.discordapp.Discord/", "snap.discord/",
                                      ".flatpak/dev.vencord.Vesktop/xdg-run/"};
    for (int d = 0; d < 4; d++) {
        if (!dirs[d] || !dirs[d][0]) continue;
        for (int i = 0; i < 10 * 4; i++) {
            struct sockaddr_un a;
            memset(&a, 0, sizeof a);
            a.sun_family = AF_UNIX;
            snprintf(a.sun_path, sizeof a.sun_path, "%s/%sdiscord-ipc-%d", dirs[d], sub[i / 10], i % 10);
            int s = socket(AF_UNIX, SOCK_STREAM, 0);
            if (s < 0) continue;
            if (connect(s, (struct sockaddr *)&a, sizeof a) == 0) return s;
            close(s);
        }
    }
    return NO_CONN;
}
static void conn_close(Conn c) { if (c >= 0) close(c); }
static int conn_write(Conn c, const void *p, int n) { return write(c, p, (size_t)n) == n; }
static int conn_avail(Conn c)
{
    char b;
    ssize_t r = recv(c, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    if (r == 0) return -1;
    if (r < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    return 1;
}
static int conn_read(Conn c, void *p, int n)
{
    int got = 0;
    while (got < n) {
        ssize_t r = read(c, (char *)p + got, (size_t)(n - got));
        if (r <= 0) return 0;
        got += (int)r;
    }
    return 1;
}
#endif

/* Discord's launch of the game for a Join when it is not running: the per-user command it runs (the registry key the
 * Discord library itself writes, HKCU\Software\Classes\discord-<id>: this executable). Once a run, after the handshake */
static void register_launch(void)
{
#ifdef _WIN32
    static int done;
    if (done || !settings_discord_join) return;
    done = 1;
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 8], key[96];
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return;
    _snwprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\"", exe);
    wchar_t id[32];
    MultiByteToWideChar(CP_UTF8, 0, app_id(), -1, id, 32);
    _snwprintf(key, sizeof key / sizeof key[0], L"Software\\Classes\\discord-%ls", id);
    static const wchar_t desc[] = L"URL:Run game OpenTM2 protocol";
    RegSetKeyValueW(HKEY_CURRENT_USER, key, NULL, REG_SZ, desc, (DWORD)sizeof desc);
    RegSetKeyValueW(HKEY_CURRENT_USER, key, L"URL Protocol", REG_SZ, L"", sizeof(wchar_t));
    wchar_t sub[128];
    _snwprintf(sub, sizeof sub / sizeof sub[0], L"%ls\\DefaultIcon", key);
    RegSetKeyValueW(HKEY_CURRENT_USER, sub, NULL, REG_SZ, exe, (DWORD)((wcslen(exe) + 1) * sizeof(wchar_t)));
    _snwprintf(sub, sizeof sub / sizeof sub[0], L"%ls\\shell\\open\\command", key);
    RegSetKeyValueW(HKEY_CURRENT_USER, sub, NULL, REG_SZ, cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
#elif defined(__linux__)
    /* Linux: the same as a hidden application of the user's for the discord-<id> links (what Discord opens), made the
     * default with xdg-mime; the executable started with no arguments, as on Windows. An AppImage: its file, not the
     * executable inside its mount. macOS: none (the app bundle's URL type, when there is one); Join still works
     * with the game running */
    static int done;
    if (done || !settings_discord_join) return;
    done = 1;
    char exe[1024] = "", dir[1100], path[1200], name[96], entry[1400];
    const char *appimage = getenv("APPIMAGE");
    if (appimage && *appimage && strlen(appimage) < sizeof exe) snprintf(exe, sizeof exe, "%s", appimage);
    else {
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n <= 0) return;
        exe[n] = 0;
    }
    const char *data = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    if (data && *data) snprintf(dir, sizeof dir, "%s/applications", data);
    else if (home && *home) snprintf(dir, sizeof dir, "%s/.local/share/applications", home);
    else return;
    snprintf(name, sizeof name, "opentm2-discord-%s.desktop", app_id());
    snprintf(path, sizeof path, "%s/%s", dir, name);
    snprintf(entry, sizeof entry,
             "[Desktop Entry]\nType=Application\nName=OpenTM2\nExec=\"%s\"\nNoDisplay=true\n"
             "MimeType=x-scheme-handler/discord-%s;\n", exe, app_id());
    char old[1400] = "";
    FILE *f = fopen(path, "r");
    if (f) {
        old[fread(old, 1, sizeof old - 1, f)] = 0;
        fclose(f);
        if (!strcmp(old, entry)) return; /* (as the last run left it) */
    }
    mkdir(dir, 0755);
    if (!(f = fopen(path, "w"))) return;
    fputs(entry, f);
    fclose(f);
    char mime[96];
    snprintf(mime, sizeof mime, "x-scheme-handler/discord-%s", app_id());
    char *argv[] = {"xdg-mime", "default", name, mime, NULL};
    pid_t pid;
    if (posix_spawnp(&pid, "xdg-mime", NULL, NULL, argv, environ) == 0) waitpid(pid, NULL, 0); /* (none: the file alone) */
#endif
}

static int send_frame(Conn c, uint32_t op, const char *json)
{
    uint32_t n = (uint32_t)strlen(json);
    uint8_t *b = malloc(8 + n);
    if (!b) return 0;
    memcpy(b, &op, 4);
    memcpy(b + 4, &n, 4);
    memcpy(b + 8, json, n);
    int ok = conn_write(c, b, (int)(8 + n));
    free(b);
    return ok;
}
static char *read_frame(Conn c, uint32_t *op) /* (malloc'd JSON, NULL: closed) */
{
    uint32_t h[2];
    if (!conn_read(c, h, 8) || h[1] > 65536) return NULL;
    char *j = malloc(h[1] + 1);
    if (!j) return NULL;
    if (!conn_read(c, j, (int)h[1])) { free(j); return NULL; }
    j[h[1]] = 0;
    *op = h[0];
    return j;
}

/* ---- JSON ---- */
static void esc(char *out, size_t cap, const char *s) /* a JSON string's inside */
{
    size_t k = 0;
    for (; s && *s && k + 7 < cap; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { out[k++] = '\\'; out[k++] = (char)ch; }
        else if (ch < 0x20) k += (size_t)snprintf(out + k, cap - k, "\\u%04x", ch);
        else out[k++] = (char)ch;
    }
    out[k] = 0;
}
static int json_str(const char *j, const char *key, char *out, int cap) /* the first "key":"value" */
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = strstr(j, pat);
    if (!p) { snprintf(pat, sizeof pat, "\"%s\": \"", key); p = strstr(j, pat); }
    if (!p) return 0;
    p += strlen(pat);
    int k = 0;
    while (*p && *p != '"' && k < cap - 1) {
        if (*p == '\\' && p[1]) p++;
        out[k++] = *p++;
    }
    out[k] = 0;
    return 1;
}

static void activity_json(char *out, size_t cap, const Activity *a, int nonce)
{
    char d[300], s[300], party[140], join[340];
    esc(d, sizeof d, a->details);
    esc(s, sizeof s, a->state);
    esc(party, sizeof party, a->party);
    esc(join, sizeof join, a->join);
#ifdef _WIN32
    unsigned long pid = (unsigned long)GetCurrentProcessId();
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    if (a->off) { snprintf(out, cap, "{\"cmd\":\"SET_ACTIVITY\",\"nonce\":\"%d\",\"args\":{\"pid\":%lu}}", nonce, pid); return; }
    int k = snprintf(out, cap, "{\"cmd\":\"SET_ACTIVITY\",\"nonce\":\"%d\",\"args\":{\"pid\":%lu,\"activity\":{", nonce, pid);
    if (d[0]) k += snprintf(out + k, cap - (size_t)k, "\"details\":\"%s\",", d);
    if (s[0]) k += snprintf(out + k, cap - (size_t)k, "\"state\":\"%s\",", s);
    if (a->start > 0) k += snprintf(out + k, cap - (size_t)k, "\"timestamps\":{\"start\":%lld},", (long long)a->start);
    if (party[0]) k += snprintf(out + k, cap - (size_t)k, "\"party\":{\"id\":\"%s\",\"size\":[%d,%d]},", party, a->size, a->max);
    if (join[0] && party[0]) k += snprintf(out + k, cap - (size_t)k, "\"secrets\":{\"join\":\"%s\"},", join);
    k += snprintf(out + k, cap - (size_t)k, "\"assets\":{\"large_image\":\"logo\",\"large_text\":\"OpenTM2\"},\"instance\":false}}}");
}

static int worker_main(void *u)
{
    (void)u;
    Conn c = NO_CONN;
    int sent_gen = -1, nonce = 1;
    uint64_t retry_at = 0;
    while (!SDL_GetAtomicInt(&quit)) {
        if (c == NO_CONN) {
            if (SDL_GetTicks() < retry_at) { SDL_Delay(200); continue; }
            retry_at = SDL_GetTicks() + 15000; /* (Discord not running: asked again every 15 s) */
            c = conn_open();
            if (c == NO_CONN) {
                if (logged_state != 0) { logged_state = 0; fprintf(stderr, "discord: not running (no status)\n"); }
                continue;
            }
            char hs[128];
            snprintf(hs, sizeof hs, "{\"v\":1,\"client_id\":\"%s\"}", app_id());
            uint32_t op = 0;
            char *ready = send_frame(c, 0, hs) ? read_frame(c, &op) : NULL;
            if (!ready || !strstr(ready, "READY")) {
                fprintf(stderr, "discord: the handshake failed (%s)\n", ready ? ready : "no answer");
                free(ready);
                conn_close(c);
                c = NO_CONN;
                continue;
            }
            free(ready);
            if (logged_state != 1) { logged_state = 1; fprintf(stderr, "discord: connected (the status shows)\n"); }
            register_launch();
            char sub[160];
            snprintf(sub, sizeof sub, "{\"cmd\":\"SUBSCRIBE\",\"evt\":\"ACTIVITY_JOIN\",\"nonce\":\"%d\",\"args\":{}}", nonce++);
            send_frame(c, 1, sub);
            sent_gen = -1;
        }
        int gen;
        Activity a;
        SDL_LockMutex(mu);
        gen = want_gen;
        a = want;
        SDL_UnlockMutex(mu);
        if (gen != sent_gen) {
            char j[2048];
            activity_json(j, sizeof j, &a, nonce++);
            if (!send_frame(c, 1, j)) { conn_close(c); c = NO_CONN; retry_at = 0; continue; }
            sent_gen = gen;
        }
        int avail = conn_avail(c);
        if (avail < 0) { /* (Discord closed: again later) */
            conn_close(c);
            c = NO_CONN;
            retry_at = SDL_GetTicks() + 5000;
            if (logged_state != 0) { logged_state = 0; fprintf(stderr, "discord: disconnected\n"); }
            continue;
        }
        while (avail > 0) {
            uint32_t op = 0;
            char *m = read_frame(c, &op);
            if (!m) { conn_close(c); c = NO_CONN; break; }
            if (op == 3) { /* (ping: the same back, pong) */ send_frame(c, 4, m); }
            else if (strstr(m, "\"ACTIVITY_JOIN\"") && strstr(m, "\"DISPATCH\"")) {
                char secret[160];
                if (json_str(m, "secret", secret, sizeof secret)) {
                    SDL_LockMutex(mu);
                    snprintf(join_got, sizeof join_got, "%s", secret);
                    SDL_UnlockMutex(mu);
                    fprintf(stderr, "discord: a Join from Discord\n");
                }
            } else if (strstr(m, "\"ERROR\"")) {
                char msg[200] = "";
                json_str(m, "message", msg, sizeof msg);
                fprintf(stderr, "discord: %s\n", msg[0] ? msg : "an error");
            }
            free(m);
            avail = c == NO_CONN ? 0 : conn_avail(c);
        }
        SDL_Delay(100);
    }
    if (c != NO_CONN) conn_close(c);
    return 0;
}

static int started(void)
{
    if (worker) return 1;
    if (!settings_discord || !app_id()[0]) return 0; /* (off from the start: never connected) */
    mu = SDL_CreateMutex();
    SDL_SetAtomicInt(&quit, 0);
    worker = mu ? SDL_CreateThread(worker_main, "discord", NULL) : NULL;
    return worker != NULL;
}

void discord_set(const char *details, const char *state, const char *party, int size, int max, const char *join, int64_t start)
{
    if (!started()) return;
    Activity a;
    memset(&a, 0, sizeof a);
    snprintf(a.details, sizeof a.details, "%s", details ? details : "");
    snprintf(a.state, sizeof a.state, "%s", state ? state : "");
    snprintf(a.party, sizeof a.party, "%s", party ? party : "");
    snprintf(a.join, sizeof a.join, "%s", join && settings_discord_join ? join : "");
    a.size = size, a.max = max, a.start = start;
    if (!settings_discord) { memset(&a, 0, sizeof a); a.off = 1; } /* (turned off while running: the status cleared) */
    SDL_LockMutex(mu);
    if (memcmp(&a, &want, sizeof a)) want = a, want_gen++;
    SDL_UnlockMutex(mu);
}

void discord_frame(void) { started(); }

int discord_take_join(char *out, int cap)
{
    if (!worker) return 0;
    SDL_LockMutex(mu);
    int got = join_got[0] != 0;
    if (got) snprintf(out, (size_t)cap, "%s", join_got), join_got[0] = 0;
    SDL_UnlockMutex(mu);
    return got;
}

void discord_shutdown(void)
{
    if (!worker) return;
    SDL_SetAtomicInt(&quit, 1);
    SDL_WaitThread(worker, NULL);
    worker = NULL;
}
