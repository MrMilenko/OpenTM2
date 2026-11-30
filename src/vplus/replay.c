/* Replays (docs/REPLAYS.md): every match recorded, offline and online, into replays/ beside the game.
 *
 * The game is deterministic (the kill cam and rollback depend on it), so a replay is a keyframe (the whole machine as a
 * joining PC is sent it, net/game_tm2.c net_state_whole) at each battle's start and after anything the inputs do not
 * carry (a resync's state), then every frame's inputs as the kill cam records them (killcam_input: per human, its pad,
 * steering, easy buttons and throttle, and which of them the frame read) with the frame's cars' hash (the check while
 * playing). Frames are written once final (online: every machine's inputs for it known): a frame rollback runs again is written as it finally ran.
 *
 * The file: chunks, each a tag byte and a 32-bit length, then its bytes:
 *   'H' the header: "key = value" lines (the version, the date, online, the Vanilla Plus values, the mods)
 *   'B' a battle's start: "key = value" lines (the arena, the game type, the players)
 *   'K' a keyframe: u32 frame, then the state ('Z' as the network's)
 *   'F' frames: u32 first frame, u32 count, u32 raw length, then the deflated frames: each u32 cars' hash, u64 the words
 *       read (bit 4 * human + kind), then those words (u32 each)
 *   'E' a battle's end: "key = value" lines (the result)
 * Settings ([replays]): record (on / off), keep (how many unnamed ones are kept: the oldest goes first). A replay's file
 * named "auto_*" is the recorder's; renamed, it is the player's and never removed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <SDL3/SDL.h>
#include "runtime/runtime.h"
#include "runtime/update.h"
#include "mods/mods.h"
#include "vplus.h"
#include "miniz.h"
#include "profile/battle.h"

size_t net_state_whole(uint8_t **out);              /* net/game_tm2.c */
int netplay_in_match(void);
int killcam_rec_get(uint64_t frame, uint32_t v[16][4], uint8_t set[16][4], uint32_t *hash); /* vplus/killcam.c */
const char *ui_folder(void);                         /* ui/options.c */
extern int rbs_resimulating;

enum { BLOCK = 150, IDLE_CLOSE = 120 * 60 }; /* (frames: about 5 s a block; 2 minutes out of battle) */
int netplay_unconfirmed_steps(void); /* net/game_tm2.c: online, the frames run but not final yet */
static uint64_t final_to; /* the battle's frames before this one are final (online: their inputs all known) */
static int rec_on = 0, keep_n = 20; /* (off until Options > Replays ships: v1.1.5; tests turn it on in [replays]) */
/* Replays kept: 10 to 200, in tens (the user's 2026-11-30); 20 by default */
void replays_set_keep(int n) { n = (n + 5) / 10 * 10; keep_n = n < 10 ? 10 : n > 200 ? 200 : n; }
static struct {
    FILE *f;
    char path[700];
    int battles;
    int online;           /* recorded online */
    uint64_t next;        /* the next frame to write */
    int have_key;         /* this battle has a keyframe */
    uint8_t *blk;         /* the frames waiting (raw) */
    size_t blk_n, blk_cap;
    uint64_t blk_first;
    int blk_frames;
    uint64_t idle;        /* frames out of battle since the last one */
} R;

static void play_check(void);
static void play_frame(uint64_t frame);
int replay_playing(void);
int replay_recording(void) { return R.f != NULL; }
void replays_ini_key(const char *key, const char *val)
{
    if (!SDL_strcasecmp(key, "record")) rec_on = SDL_strcasecmp(val, "off") != 0;
    else if (!SDL_strcasecmp(key, "keep")) replays_set_keep(atoi(val));
}
void replays_ini_write(FILE *f)
{
    fprintf(f, "[replays]\n; record: every match recorded into replays/ (on or off)\n");
    fprintf(f, "record = %s\n", rec_on ? "on" : "off");
    fprintf(f, "; keep: how many recorded replays are kept (the oldest goes first; a renamed one is always kept)\n");
    fprintf(f, "keep = %d\n", keep_n);
}
int replays_record(void) { return rec_on; }
void replays_set_record(int on) { rec_on = on != 0; }
int replays_keep(void) { return keep_n; }


void replay_shutdown(void);
static void chunk(char tag, const void *p, size_t n)
{
    if (!R.f) return;
    uint32_t len = (uint32_t)n;
    fputc(tag, R.f);
    fwrite(&len, 4, 1, R.f);
    if (n) fwrite(p, 1, n, R.f);
}
static void chunk_text(char tag, const char *s) { chunk(tag, s, strlen(s)); }

/* the oldest of the recorder's own past `keep`, removed */
static void prune(void)
{
    char dir[700];
    snprintf(dir, sizeof dir, "%sreplays", ui_folder());
    int n = 0;
    char **names = SDL_GlobDirectory(dir, "auto_*.tm2r", 0, &n);
    if (!names) return;
    /* (their names are their dates, oldest first) */
    qsort(names, (size_t)n, sizeof *names, (int (*)(const void *, const void *))strcmp);
    for (int i = 0; i + keep_n < n; i++) {
        char p[900];
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        if (strcmp(p, R.path)) remove(p);
    }
    SDL_free(names);
}

static int key_busy(void);
static void flush_block(void)
{
    if (!R.blk_frames || !R.f || key_busy()) return;
    mz_ulong z = mz_compressBound((mz_ulong)R.blk_n);
    uint8_t *out = malloc(12 + z);
    if (out && mz_compress2(out + 12, &z, R.blk, (mz_ulong)R.blk_n, 6) == MZ_OK) {
        uint32_t first = (uint32_t)R.blk_first, count = (uint32_t)R.blk_frames, raw = (uint32_t)R.blk_n;
        memcpy(out, &first, 4); memcpy(out + 4, &count, 4); memcpy(out + 8, &raw, 4);
        chunk('F', out, 12 + z);
    }
    free(out);
    R.blk_n = 0;
    R.blk_frames = 0;
    fflush(R.f);
}
static void put_frame(uint64_t frame)
{
    uint32_t v[16][4], hash;
    uint8_t set[16][4];
    if (!killcam_rec_get(frame, v, set, &hash)) return;
    if (!R.blk_frames) R.blk_first = frame;
    if (R.blk_cap < R.blk_n + 12 + 256 && !(R.blk = realloc(R.blk, R.blk_cap = R.blk_n + 65536))) { R.blk_cap = R.blk_n = 0; return; }
    uint64_t mask = 0;
    for (int h = 0; h < 16; h++) for (int k = 0; k < 4; k++) if (set[h][k]) mask |= 1ull << (4 * h + k);
    memcpy(R.blk + R.blk_n, &hash, 4); R.blk_n += 4;
    memcpy(R.blk + R.blk_n, &mask, 8); R.blk_n += 8;
    for (int h = 0; h < 16; h++) for (int k = 0; k < 4; k++)
        if (set[h][k]) { memcpy(R.blk + R.blk_n, &v[h][k], 4); R.blk_n += 4; }
    if (++R.blk_frames >= BLOCK) flush_block(); /* (a keyframe still packing: they wait) */
}

static void header(void)
{
    char t[8192], *w = t, *end = t + sizeof t;
    time_t now = time(NULL);
    struct tm tm = *localtime(&now);
    w += snprintf(w, (size_t)(end - w), "format = 1\nversion = %s\ndate = %04d-%02d-%02d %02d:%02d\nonline = %d\n",
                  update_current(), tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, netplay_in_match());
    for (int i = 0; i < VP_COUNT && w < end - 64; i++) w += snprintf(w, (size_t)(end - w), "vp %s = %d\n", vp_changes[i].key, vp_value((VpChangeId)i));
    /* the mods: the mod cars in their table's order (the cars' numbers in the keyframe are 0x20 + their place), then the
     * other mods on (arenas); playback puts this list in force as a server's (mods_online_set) */
    int mod_cars_count(void), mod_car_mod(int number); /* vplus/mod_cars.c */
    for (int k = 0; k < mod_cars_count() && w < end - 96; k++) {
        const Mod *m = mods_get(mod_car_mod(0x20 + k));
        if (m) w += snprintf(w, (size_t)(end - w), "mod = %s %016llx %s\n", m->uid, m->fingerprint, m->name);
    }
    for (int i = 0; i < mods_count() && w < end - 96; i++) {
        const Mod *m = mods_get(i);
        if (mod_on(m) && m->kind != MOD_SKIN && m->kind != MOD_CHARACTER)
            w += snprintf(w, (size_t)(end - w), "mod = %s %016llx %s\n", m->uid, m->fingerprint, m->name);
    }
    chunk_text('H', t);
}
static void open_file(void)
{
    char dir[700];
    snprintf(dir, sizeof dir, "%sreplays", ui_folder());
    SDL_CreateDirectory(dir);
    time_t now = time(NULL);
    struct tm tm = *localtime(&now);
    snprintf(R.path, sizeof R.path, "%s/auto_%04d%02d%02d_%02d%02d%02d.tm2r", dir, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);
    static int at_exit;
    if (!at_exit) { at_exit = 1; atexit(replay_shutdown); }
    R.f = fopen(R.path, "wb");
    if (!R.f) { fprintf(stderr, "replay: cannot write %s\n", R.path); return; }
    fwrite("OTM2RPL1", 1, 8, R.f);
    header();
    R.battles = 0;
    R.online = netplay_in_match();
    fprintf(stderr, "replay: recording into %s\n", R.path);
    prune();
}
static void close_file(void)
{
    if (!R.f) return;
    flush_block();
    fclose(R.f);
    R.f = NULL;
    fprintf(stderr, "replay: %s done (%d battle%s)\n", R.path, R.battles, R.battles == 1 ? "" : "s");
}

/* A keyframe: the machine copied now (on the game's thread: its RAM and the devices), packed and deflated on a thread of
 * its own (about 100 ms: online the others would wait for this machine), written once done; the frames after it wait
 * in memory meanwhile (flush_block) */
size_t net_state_raw(uint8_t **raw);                                   /* net/game_tm2.c */
size_t net_state_pack_raw(const uint8_t *raw, size_t n, uint8_t **out);
static struct { SDL_Thread *t; uint8_t *raw, *z; size_t n, zn; uint32_t frame; uint64_t t0; } KT;
static SDL_AtomicInt key_done;
static int KT_done(void) { return SDL_GetAtomicInt(&key_done) != 0; }
static int key_pack(void *u) { (void)u; KT.zn = net_state_pack_raw(KT.raw, KT.n, &KT.z); SDL_SetAtomicInt(&key_done, 1); return 0; }
static void key_finish(int wait) /* a keyframe packed: written (wait: until it is) */
{
    if (!KT.t || (!wait && !KT_done())) return;
    SDL_SetAtomicInt(&key_done, 0);
    SDL_WaitThread(KT.t, NULL);
    KT.t = NULL;
    free(KT.raw);
    KT.raw = NULL;
    if (KT.zn && R.f) {
        uint8_t *c = malloc(4 + KT.zn);
        if (c) {
            memcpy(c, &KT.frame, 4);
            memcpy(c + 4, KT.z, KT.zn);
            chunk('K', c, 4 + KT.zn);
            free(c);
        }
        fprintf(stderr, "replay: keyframe at frame %u (%u KB, packed in %.0f ms)\n", KT.frame, (unsigned)(KT.zn / 1024),
                (SDL_GetTicksNS() - KT.t0) / 1e6);
    } else if (!KT.zn) fprintf(stderr, "replay: no keyframe at frame %u\n", KT.frame);
    free(KT.z);
    KT.z = NULL;
    KT.zn = 0;
}
static void keyframe(uint64_t frame)
{
    key_finish(1); /* (one before it still packing: written first) */
    uint64_t t0 = SDL_GetTicksNS();
    KT.n = net_state_raw(&KT.raw);
    if (!KT.n) { fprintf(stderr, "replay: no keyframe at frame %llu\n", (unsigned long long)frame); return; }
    flush_block();
    KT.frame = (uint32_t)frame;
    KT.t0 = t0;
    KT.zn = 0;
    SDL_SetAtomicInt(&key_done, 0);
    KT.t = SDL_CreateThread(key_pack, "replay keyframe", NULL);
    if (!KT.t) { key_pack(NULL); KT.t = NULL; } /* (no thread: here) */
    R.have_key = 1;
    R.next = frame;
    if (getenv("TM2PC_REPLAY_DEBUG"))
        fprintf(stderr, "replay: keyframe at frame %llu copied in %.1f ms\n", (unsigned long long)frame, (SDL_GetTicksNS() - t0) / 1e6);
}

/* killcam_frame, each live battle frame's start (frame: the frame about to run) */
void replay_battle_frame(uint64_t frame)
{
    R.idle = 0;
    play_check();
    if (replay_playing()) { play_frame(frame); return; } /* (a replay playing is not recorded) */
    if (!rec_on && !R.f) return;
    if (rbs_resimulating) return;
    key_finish(0); /* (a keyframe packed meanwhile: written) */
    if (frame == 0 || !R.have_key) {
        if (!R.f) open_file();
        if (!R.f) return;
        if (frame == 0) { /* a battle's start */
            flush_block();
            char b[256];
            int ui_play_players(void);
            snprintf(b, sizeof b, "battle = %d\narena = %d\nplayers here = %d\n", R.battles, mem_r8(&M.cpu, GA(0x8016475Cu) + 24),
                     ui_play_players());
            chunk_text('B', b);
            chunk('M', battle_match(), sizeof(MatchSetup)); /* (the match's rules and game type, as the port ran it: online, the host's) */
            chunk('T', battle_match_type(), sizeof(GameType));
            R.battles++;
        }
        keyframe(frame);
        return;
    }
    int back = netplay_unconfirmed_steps();
    final_to = frame > (uint64_t)back ? frame - (uint64_t)back : 0;
    while (R.next < final_to) put_frame(R.next++);
}
/* net/game_tm2.c: the host's state just put in place (a joining PC's battle start, a resync) */
void replay_state_loaded(void)
{
    int killcam_battle_frame(void);
    if (!R.f) return;
    flush_block();
    keyframe((uint64_t)killcam_battle_frame());
}
/* the battle over (its results: ui/options.c; else killcam_frame out of battle): its last frames, its result */
static void play_report(void);
void replay_battle_over(const char *result)
{
    play_report();
    if (!R.have_key) return;
    key_finish(1);
    int killcam_battle_frame(void);
    /* (the frames the kill cam recorded and that are final: online, a player who left or was cut off keeps only the
     * frames every machine's inputs were known for, so a replay never plays a guess) */
    uint64_t last = (uint64_t)killcam_battle_frame();
    int back = netplay_unconfirmed_steps();
    if (back) last = last > (uint64_t)back ? last - (uint64_t)back : 0;
    else if (R.online && !netplay_in_match() && final_to < last) last = final_to; /* (the session gone: the last known final) */
    while (R.next < last) put_frame(R.next++);
    flush_block();
    char e[200];
    snprintf(e, sizeof e, "frames = %llu\nresult = %s\n", (unsigned long long)last, result ? result : "");
    chunk_text('E', e);
    fflush(R.f);
    R.have_key = 0;
}
/* killcam_frame, out of battle: the battle's last frames written; a while out of battle, the file closed */
void replay_out_of_battle(void)
{
    replay_battle_over(NULL);
    if (R.f && ++R.idle > IDLE_CLOSE) close_file();
}
static int key_busy(void) { return KT.t != NULL; }
void replay_shutdown(void) { if (R.have_key) replay_out_of_battle(); close_file(); }

/* ---- playback (for now tests: TM2PC_REPLAY_PLAY=<file>, the next battle replaced by the file's first: its keyframe put
 * in place at the battle's start, then its frames' inputs; each frame's cars checked against the recorded hash) ---- */
typedef struct { uint32_t hash; uint64_t mask; uint32_t v[64]; } PFrame;
static struct {
    int tried, on, ended;
    uint8_t *key; size_t key_n; uint64_t key_frame;
    PFrame *fr; uint64_t first, n;
    uint64_t parted;      /* the first frame whose cars differed (+1), 0 none */
    uint64_t checked;
    int online;           /* recorded online: the online rules while it plays (vp_online_rules) */
    char path[900];       /* its file (RESTART: again) */
    char mod_uid[MODS_MAX][40], mod_name[MODS_MAX][64]; /* the mods it was recorded with, in order */
    unsigned long long mod_fp[MODS_MAX];
    int mods;
    MatchSetup match;     /* the battle's rules and game type (as the port ran it) */
    GameType type;
    int have_match, have_type, players; /* players: on the recording PC */
    int vp[VP_COUNT], vp_had[VP_COUNT], vp_saved[VP_COUNT]; /* the Vanilla Plus values it ran with (had: in the file) */
} P;
int replay_online(void) { return P.on && P.online; }
static void play_header(const char *t, size_t n)
{
    char line[256];
    for (size_t i = 0; i < n;) {
        size_t k = 0;
        while (i < n && t[i] != '\n' && k < sizeof line - 1) line[k++] = t[i++];
        line[k] = 0;
        i++;
        char key[96];
        int v;
        char uid[40], name[64] = "";
        unsigned long long fp;
        if (sscanf(line, "online = %d", &v) == 1) P.online = v;
        else if (P.mods < MODS_MAX && sscanf(line, "mod = %39s %llx %63[^\n]", uid, &fp, name) >= 2) {
            snprintf(P.mod_uid[P.mods], 40, "%s", uid);
            snprintf(P.mod_name[P.mods], 64, "%s", name);
            P.mod_fp[P.mods++] = fp;
        }
        else if (sscanf(line, "vp %95s = %d", key, &v) == 2)
            for (int j = 0; j < VP_COUNT; j++)
                if (!strcmp(vp_changes[j].key, key)) { P.vp[j] = v; P.vp_had[j] = 1; }
    }
}
static void play_rules(int on) /* the file's Vanilla Plus values in place while it plays, the player's back after */
{
    for (int j = 0; j < VP_COUNT; j++) {
        if (!P.vp_had[j]) continue;
        if (on) { P.vp_saved[j] = vp_value((VpChangeId)j); vp_set((VpChangeId)j, P.vp[j]); }
        else vp_set((VpChangeId)j, P.vp_saved[j]);
    }
}
int netplay_in_match(void);
static int play_load(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = len > 8 ? malloc((size_t)len) : NULL;
    if (!d || fread(d, 1, (size_t)len, f) != (size_t)len || memcmp(d, "OTM2RPL1", 8)) { fclose(f); free(d); return 0; }
    fclose(f);
    size_t i = 8;
    int battle = -1, frames_seen = 0;
    while (i + 5 <= (size_t)len) {
        char tag = (char)d[i];
        uint32_t n;
        memcpy(&n, d + i + 1, 4);
        const uint8_t *b = d + i + 5;
        if (i + 5 + n > (size_t)len) break;
        i += 5 + n;
        if (tag == 'H') { play_header((const char *)b, n); continue; }
        if (tag == 'B') {
            if (++battle > 0) break;
            char t[256];
            size_t k = n < sizeof t - 1 ? n : sizeof t - 1;
            memcpy(t, b, k);
            t[k] = 0;
            const char *ph = strstr(t, "players here = ");
            P.players = ph ? atoi(ph + 15) : 1;
            continue;
        }
        if (battle == 0 && tag == 'M' && n == sizeof(MatchSetup)) { memcpy(&P.match, b, n); P.have_match = 1; continue; }
        if (battle == 0 && tag == 'T' && n == sizeof(GameType)) { memcpy(&P.type, b, n); P.have_type = 1; continue; }
        if (battle != 0) continue;
        if (tag == 'K' && !frames_seen && n > 4) { /* (the battle's start: the last keyframe before its frames) */
            free(P.key);
            P.key = malloc(n - 4);
            memcpy(P.key, b + 4, n - 4);
            P.key_n = n - 4;
            uint32_t fr;
            memcpy(&fr, b, 4);
            P.key_frame = fr;
        } else if (tag == 'F' && n > 12) {
            uint32_t first, count, raw;
            memcpy(&first, b, 4); memcpy(&count, b + 4, 4); memcpy(&raw, b + 8, 4);
            uint8_t *u = malloc(raw);
            mz_ulong ul = raw;
            if (!u || mz_uncompress(u, &ul, b + 12, n - 12) != MZ_OK) { free(u); continue; }
            if (!frames_seen) P.first = first;
            frames_seen = 1;
            uint64_t need = first + count - P.first;
            if (need > P.n) { P.fr = realloc(P.fr, need * sizeof *P.fr); memset(P.fr + P.n, 0, (need - P.n) * sizeof *P.fr); P.n = need; }
            const uint8_t *r = u;
            for (uint32_t k = 0; k < count && r + 12 <= u + ul; k++) {
                PFrame *pf = &P.fr[first + k - P.first];
                memcpy(&pf->hash, r, 4); memcpy(&pf->mask, r + 4, 8); r += 12;
                for (int j = 0; j < 64; j++) if (pf->mask >> j & 1) { memcpy(&pf->v[j], r, 4); r += 4; }
            }
            free(u);
        } else if (tag == 'E') break;
    }
    free(d);
    fprintf(stderr, "replay: %s: keyframe at frame %llu (%u KB), frames %llu..%llu\n", path, (unsigned long long)P.key_frame,
            (unsigned)(P.key_n / 1024), (unsigned long long)P.first, (unsigned long long)(P.first + P.n));
    return P.key != NULL && P.n > 0;
}
int replay_playing(void) { return P.on; }
/* replay_battle_frame's: a live frame's start while a replay plays */
static void play_frame(uint64_t frame)
{
    int net_state_whole_load(const uint8_t *in, size_t len);
    if (frame == 0 && !P.checked) {
        if (!net_state_whole_load(P.key, P.key_n)) { fprintf(stderr, "replay: the keyframe did not load\n"); P.on = 0; return; }
        play_rules(1);
        fprintf(stderr, "replay: playing from frame %llu%s\n", (unsigned long long)P.key_frame, P.online ? " (an online match's)" : "");
        P.checked = 1;
        return;
    }
    if (frame == 0) return;
    { /* the speed: R2 faster (1x, 2x, 4x), L2 slower (to half): the viewer's own pad */
        extern int rt_speed; /* main.c */
        static uint16_t prev = 0xFFFF;
        uint16_t pad = (uint16_t)~M.pad_buttons[0], pressed = (uint16_t)(pad & ~prev);
        prev = pad;
        int was = rt_speed;
        if (pressed & 0x0200) rt_speed = rt_speed >= 400 ? 400 : rt_speed * 2;
        if (pressed & 0x0100) rt_speed = rt_speed <= 50 ? 50 : rt_speed / 2;
        if (rt_speed != was) {
            fprintf(stderr, "replay: speed %d%%\n", rt_speed);
            char t[24];
            snprintf(t, sizeof t, rt_speed == 50 ? "SPEED 1/2" : "SPEED %dX", rt_speed / 100);
            void vp_net_notice(const char *t); /* vplus/fixes.c: the message line's notice */
            vp_net_notice(t);
        }
    }
    uint32_t v[16][4], hash;
    uint8_t set[16][4];
    uint64_t done = frame - 1; /* (the frame just ended: its cars against the recorded) */
    if (done >= P.first && done < P.first + P.n && killcam_rec_get(done, v, set, &hash)) {
        P.checked++;
        if (hash != P.fr[done - P.first].hash && !P.parted) {
            P.parted = done + 1;
            fprintf(stderr, "replay: frame %llu differs from the recording (cars %08x, recorded %08x)\n", (unsigned long long)done,
                    hash, P.fr[done - P.first].hash);
        }
    }
    if (frame >= P.first + P.n && !P.ended) {
        P.ended = 1;
        fprintf(stderr, "replay: the recording's end at frame %llu: %s\n", (unsigned long long)frame,
                P.parted ? "it differed" : "every frame as recorded");
    }
}
/* killcam_input's: a frame's input while a replay plays (the recorded one; Start never pressed) */
uint32_t replay_input(int kind, int player, uint32_t live)
{
    if (!P.on || player < 0 || player > 15 || kind < 0 || kind > 3) return live;
    int killcam_battle_frame(void);
    uint64_t f = (uint64_t)killcam_battle_frame();
    if (f < P.first || f >= P.first + P.n) return live;
    const PFrame *pf = &P.fr[f - P.first];
    uint32_t v = (pf->mask >> (4 * player + kind) & 1) ? pf->v[4 * player + kind] : live;
    if (kind == 0) v = (v | 0x0008u) & (live | ~0x0008u); /* (Start: the viewer's own, never the recording's: the pause menu,
                                                            * photo mode) */
    return v;
}
static void play_check(void)
{
    if (P.tried) return;
    P.tried = 1;
    const char *replay_pending_path(void);
    const char *p = replay_pending_path();
    if (p && play_load(p)) { P.on = 1; snprintf(P.path, sizeof P.path, "%s", p); }
}
static void play_report(void)
{
    if (!P.on || P.ended == 2 || P.checked < 2) return; /* (a menu frame before it played: not its end) */
    P.ended = 2;
    { extern int rt_speed; rt_speed = 100; } /* (the results at their own pace) */
    play_rules(0);
    fprintf(stderr, "replay: the battle over: %llu frames checked, %s\n", (unsigned long long)(P.checked > 0 ? P.checked - 1 : 0),
            P.parted ? "it differed" : "every frame as recorded");
}

/* Playback's start (ui/options.c's title screen, tests: TM2PC_REPLAY_PLAY): the file's first battle set up as it was
 * loaded (its rules and game type over the player's, as an online joiner's; the session's settings and every car's number
 * from its keyframe's RAM), then the game's own load from there (screenWorldGlobe: a Challenge Match's goes straight to
 * the session, which loads the arena and the cars). At the battle's first frame its keyframe takes the machine. Returns
 * the screen to go to, 0 when there is nothing to play; *players: the views the recording PC had */
uint32_t replay_launch(int *players)
{
    play_check();
    if (!P.on || !P.have_match || !P.have_type) return 0;
    for (int i = 0; i < P.mods; i++)
        if (mods_find(P.mod_uid[i], P.mod_fp[i]) < 0) {
            fprintf(stderr, "replay: it needs the mod %s (that version), not here\n", P.mod_name[i][0] ? P.mod_name[i] : P.mod_uid[i]);
            P.on = 0;
            return 0;
        }
    mods_online_set((const char (*)[40])P.mod_uid, P.mod_fp, P.mods); /* (exactly its mods, in its order) */
    int net_state_whole_peek(const uint8_t *in, size_t len, uint32_t addr, void *out, size_t n); /* net/game_tm2.c */
    uint8_t buf[96];
    struct { const char *sym; uint32_t addr, n; } part[] = {
        {NULL, GA(0x8016475Cu), 48},              /* sessionSettings */
        {"portSettingsHumanCar", 0, 2 * 16},      /* the cars' numbers (car_numbers.h) */
        {"portSettingsOpponentCar", 0, 2 * 16},
        {"sessionPortHumanCars", 0, 14},          /* players 3..'s settings bytes */
    };
    for (unsigned i = 0; i < sizeof part / sizeof part[0]; i++) {
        uint32_t a = part[i].sym ? port_sym(part[i].sym) : part[i].addr;
        if (!a) continue;
        if (!net_state_whole_peek(P.key, P.key_n, a, buf, part[i].n)) { fprintf(stderr, "replay: its setup could not be read\n"); P.on = 0; return 0; }
        for (uint32_t k = 0; k < part[i].n; k++) mem_w8(&M.cpu, a + k, buf[k]);
    }
    battle_match_override(&P.match);
    battle_type_override(&P.type);
    *players = P.players < 1 ? 1 : P.players > 4 ? 4 : P.players;
    fprintf(stderr, "replay: the battle set up (arena %d, %d player%s here, %s)\n", mem_r8(&M.cpu, GA(0x8016475Cu) + 24), *players,
            *players == 1 ? "" : "s", P.type.name);
    return GA(0x801334E8u); /* (screenWorldGlobe) */
}
/* its end: the player's own rules again */
void replay_stop(void)
{
    if (!P.on) return;
    play_report();
    battle_match_override(NULL);
    battle_type_override(NULL);
    mods_online_set(NULL, NULL, 0); /* (the player's own mods again) */
    P.on = 0;
    int replay_pending(void);
    if (replay_pending()) { /* (RESTART: the file read again at the title) */
        free(P.key);
        free(P.fr);
        memset(&P, 0, sizeof P);
    }
}


/* ---- Options > Replays (ui/options.c): the files, newest first; rename, delete, watch ---- */
#include "vplus/replay.h"
static int info_read(const char *dir, const char *file, ReplayInfo *o)
{
    memset(o, 0, sizeof *o);
    snprintf(o->file, sizeof o->file, "%s", file);
    snprintf(o->name, sizeof o->name, "%s", file);
    char *dot = strrchr(o->name, '.');
    if (dot) *dot = 0;
    o->named = strncmp(file, "auto_", 5) != 0;
    char p[900];
    snprintf(p, sizeof p, "%s/%s", dir, file);
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    char magic[8];
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "OTM2RPL1", 8)) { fclose(f); return 0; }
    for (;;) {
        int tag = fgetc(f);
        uint32_t n;
        if (tag == EOF || fread(&n, 4, 1, f) != 1) break;
        if (tag == 'H' || tag == 'B' || tag == 'E' || tag == 'T') {
            uint8_t *b = malloc(n + 1);
            if (!b || fread(b, 1, n, f) != n) { free(b); break; }
            b[n] = 0;
            const char *t = (const char *)b, *v;
            if (tag == 'H') {
                for (const char *q = strstr(t, "mod = "); q && !o->missing[0]; q = strstr(q + 6, "mod = ")) {
                    char uid[40], name[64] = "";
                    unsigned long long fp;
                    if (sscanf(q, "mod = %39s %llx %63[^\n]", uid, &fp, name) >= 2 && mods_find(uid, fp) < 0)
                        snprintf(o->missing, sizeof o->missing, "%s", name[0] ? name : uid);
                }
                if ((v = strstr(t, "version = "))) sscanf(v + 10, "%15s", o->version);
                if ((v = strstr(t, "date = "))) sscanf(v + 7, "%23[^\n]", o->date);
                if ((v = strstr(t, "online = "))) o->online = atoi(v + 9);
            } else if (tag == 'B') {
                if (!o->battles && (v = strstr(t, "arena = "))) o->arena = atoi(v + 8);
                o->battles++;
            } else if (tag == 'T' && n == sizeof(GameType) && !o->type[0]) {
                snprintf(o->type, sizeof o->type, "%s", ((const GameType *)b)->name);
            } else if (tag == 'E' && (v = strstr(t, "result = "))) {
                sscanf(v + 9, "%63[^\n]", o->result);
            }
            free(b);
        } else if (fseek(f, (long)n, SEEK_CUR)) break;
    }
    fseek(f, 0, SEEK_END);
    o->bytes = ftell(f);
    fclose(f);
    o->same_version = !strcmp(o->version, update_current());
    return o->battles > 0;
}
static int info_newest_first(const void *a, const void *b)
{
    return strcmp(((const ReplayInfo *)b)->date, ((const ReplayInfo *)a)->date);
}
int replays_list(ReplayInfo *out, int max)
{
    char dir[700];
    snprintf(dir, sizeof dir, "%sreplays", ui_folder());
    int n = 0, got = 0;
    char **names = SDL_GlobDirectory(dir, "*.tm2r", 0, &n);
    for (int i = 0; names && i < n && got < max; i++)
        if (info_read(dir, names[i], &out[got])) got++;
    SDL_free(names);
    qsort(out, (size_t)got, sizeof *out, info_newest_first);
    return got;
}
static char pending_play[900];
static int env_used; /* (tests: TM2PC_REPLAY_PLAY started once) */
int replay_pending(void) { return pending_play[0] != 0 || (getenv("TM2PC_REPLAY_PLAY") && !env_used); }
void replay_select(const char *file)
{
    snprintf(pending_play, sizeof pending_play, "%sreplays/%s", ui_folder(), file);
    memset(&P, 0, sizeof P); /* (a new one: tried again) */
}
const char *replay_pending_path(void) { return pending_play[0] ? pending_play : env_used ? NULL : getenv("TM2PC_REPLAY_PLAY"); }
void replay_pending_clear(void) { if (!pending_play[0]) env_used = 1; pending_play[0] = 0; }
/* a new name (letters, digits, spaces, - and _): the file renamed, kept for good (not the recorder's any more); 1 done */
int replay_rename(const char *file, const char *name)
{
    char clean[64];
    int k = 0;
    for (const char *c = name; *c && k < (int)sizeof clean - 1; c++)
        if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == ' ' || *c == '-' || *c == '_')
            clean[k++] = *c;
    clean[k] = 0;
    while (k && clean[k - 1] == ' ') clean[--k] = 0;
    if (!k || !strncmp(clean, "auto_", 5)) return 0;
    char from[900], to[900];
    snprintf(from, sizeof from, "%sreplays/%s", ui_folder(), file);
    snprintf(to, sizeof to, "%sreplays/%s.tm2r", ui_folder(), clean);
    FILE *t = fopen(to, "rb");
    if (t) { fclose(t); return 0; } /* (that name taken) */
    if (!strcmp(from, R.path)) return 0; /* (the one being recorded) */
    return rename(from, to) == 0;
}
int replay_delete(const char *file)
{
    char p[900];
    snprintf(p, sizeof p, "%sreplays/%s", ui_folder(), file);
    if (!strcmp(p, R.path)) return 0;
    return remove(p) == 0;
}
/* the results' RESTART (ui/options.c): the same file again from its start, once this one has stopped */
void replay_restart_request(void)
{
    const char *p = replay_pending_path();
    static char again[900];
    snprintf(again, sizeof again, "%s", P.path);
    if (!again[0] && p) snprintf(again, sizeof again, "%s", p);
    snprintf(pending_play, sizeof pending_play, "%s", again);
}

