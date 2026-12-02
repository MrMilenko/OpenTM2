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
#include "mods/mod_arena.h"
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
static int rec_on = 1, keep_n = 20; /* (on from v1.1.5: every match recorded, the 20 newest kept) */
/* Replays kept: 10 to 200, in tens (the user's 2026-11-30); 20 by default */
void replays_set_keep(int n) { n = (n + 5) / 10 * 10; keep_n = n < 10 ? 10 : n > 200 ? 200 : n; }
static struct {
    FILE *f;
    char path[700];
    int battles;
    int online;           /* recorded online */
    int key_due;          /* a battle begun: its keyframe at frame 1 */
    int f_written;        /* this battle: frame chunks written */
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
        R.f_written++;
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

/* The layout a keyframe needs (another version can play a replay only at the same one; the user's 2026-12-01: a newer
 * version may play it, warned it can differ): where the game's code and data are (rc_layout_id, the recompiler's) and
 * the shape of the port's own part of the state */
extern const char rc_layout_id[];
uint32_t killcam_state_layout(void); /* vplus/killcam.c */
const char *replay_layout(void)
{
    static char s[40];
    if (!s[0]) {
        snprintf(s, sizeof s, "%s-%08x", rc_layout_id, killcam_state_layout());
        fprintf(stderr, "replay: this version's layout %s\n", s);
    }
    return s;
}
#define REPLAY_LAYOUT_V114 "08bc7063a0bb-8a1f0ac7" /* (the v1.1.4 release's: its build logged it, and its replays play here frame for frame) */
/* the versions from before the layout was written in a replay (v1.1.4): theirs, as their builds had it */
static const struct { const char *version, *layout; } known_layouts[] = {
    {"v1.1.4", REPLAY_LAYOUT_V114},
};
static const char *layout_of_version(const char *version)
{
    for (size_t i = 0; i < sizeof known_layouts / sizeof known_layouts[0]; i++)
        if (!strcmp(known_layouts[i].version, version)) return known_layouts[i].layout;
    return "";
}

static void header(void)
{
    char t[8192], *w = t, *end = t + sizeof t;
    time_t now = time(NULL);
    struct tm tm = *localtime(&now);
    w += snprintf(w, (size_t)(end - w), "format = 1\nversion = %s\nlayout = %s\ndate = %04d-%02d-%02d %02d:%02d\nonline = %d\n",
                  update_current(), replay_layout(), tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
                  netplay_in_match());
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
    { /* the arena the keyframe has (a battle joined while it was on: the host's, not the one this PC loaded first, which
       * its 'B' chunk names; Joodeh's 2026-12-01: "1 OF 34: LOS ANGELES" played Cyburbia) */
        char a[32];
        snprintf(a, sizeof a, "arena = %d\n", mem_r8(&M.cpu, GA(0x8016475Cu) + 24));
        chunk_text('A', a);
    }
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

/* tests: TM2PC_REPLAY_DUMP=<path>,<frame>: the cars' records (2 humans, 9 computer cars) as frame <frame> starts, recording
 * or playing (<path>.rec / <path>.play): what parts the two */
#include "runtime/rebase_table.h"
#include "cars.h"
static void test_dump(uint64_t frame)
{
    static int read = 0;
    static char path[600];
    static long long at = -1;
    if (!read) {
        read = 1;
        const char *e = getenv("TM2PC_REPLAY_DUMP");
        if (e && sscanf(e, "%599[^,],%lld", path, &at) != 2) at = -1;
    }
    if (at < 0 || (long long)frame != at) return;
    char p[700];
    snprintf(p, sizeof p, "%s.%s", path, replay_playing() ? "play" : "rec");
    FILE *f = fopen(p, "wb");
    fprintf(stderr, "replay: test dump at frame %lld into %s: %s\n", at, p, f ? "written" : "cannot write");
    if (!f) return;
    if (getenv("TM2PC_REPLAY_DUMP_RAM")) /* (the whole of the game's RAM: two runs diffed) */
        for (uint32_t i = 0; i < 0x200000u; i++) fputc(mem_r8(&M.cpu, GA(0x80000000u) + i), f);
    else {
        for (uint32_t i = 0; i < 2 * HUMAN_REC_SIZE; i++) fputc(mem_r8(&M.cpu, HUMAN_REC(0) + i), f);
        for (uint32_t i = 0; i < 9 * AI_REC_SIZE; i++) fputc(mem_r8(&M.cpu, AI_REC(0) + i), f);
    }
    fclose(f);
}
/* killcam_frame, each live battle frame's start (frame: the frame about to run) */
void replay_battle_frame(uint64_t frame)
{
    test_dump(frame);
    R.idle = 0;
    play_check();
    if (replay_playing()) { play_frame(frame); return; } /* (a replay playing is not recorded) */
    static int test_rec = -1; /* tests: TM2PC_REPLAY_RECORD=1, recorded whatever the setting */
    if (test_rec < 0) test_rec = getenv("TM2PC_REPLAY_RECORD") != NULL;
    if (!rec_on && !test_rec && !R.f) return;
    if (rbs_resimulating) return;
    key_finish(0); /* (a keyframe packed meanwhile: written) */
    /* a battle's start (frame 0): its chunk; its keyframe a frame later, at frame 1's start, once the port's battle-start
     * work has run (where the cars start, its own blocks set: some of it reads the port's state outside the keyframe; a
     * tournament's replay parted at frame 1) */
    if (frame == 0 || (frame >= 1 && R.key_due) || !R.have_key) {
        if (!R.f) open_file();
        if (!R.f) return;
        if (frame == 0) { /* a battle's start */
            flush_block();
            char b[1200];
            int ui_play_players(void);
            int ui_replay_survival(void); /* ui/options.c */
            int ui_battle_live(void);
            /* (live: the port's Challenge Match rules ran (a Challenge Match, Survival); a tournament's level without them) */
            snprintf(b, sizeof b, "battle = %d\narena = %d\nplayers here = %d\nsurvival = %d\nlive = %d\n", R.battles,
                     mem_r8(&M.cpu, GA(0x8016475Cu) + 24), ui_play_players(), ui_replay_survival(), ui_battle_live());
            int music_mod_level(void); /* music/music.c */
            if (mod_arena_on()) /* (a mod arena: which one, the level number the same for all of them; its music) */
                snprintf(b + strlen(b), sizeof b - strlen(b), "mod arena = %s\nmod music = %d\n", mod_arena_uid(), music_mod_level());
            { /* each player's name as the feed and the markers show it (online: each one's own; the viewer's PC has other
               * profiles: Joodeh's 2026-12-01, his name on another player's car) */
                void vp_human_name_upper(int h, char *out, size_t n); /* vplus/fixes.c */
                int humans = (int)mem_r32(&M.cpu, GA(0x80181014u));
                for (int h = 0; h < humans && h < 16; h++) {
                    char nm[32];
                    vp_human_name_upper(h, nm, sizeof nm);
                    for (char *q = nm; *q; q++) if (*q == '\n' || *q == '\r') *q = ' ';
                    snprintf(b + strlen(b), sizeof b - strlen(b), "name %d = %s\n", h, nm);
                }
            }
            chunk_text('B', b);
            chunk('M', battle_match(), sizeof(MatchSetup)); /* (the match's rules and game type, as the port ran it: online, the host's) */
            chunk('T', battle_match_type(), sizeof(GameType));
            R.battles++;
            R.key_due = 1;
            R.have_key = 0;
            R.f_written = 0;
            return;
        }
        R.key_due = 0;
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
    if (!R.f) return;
    /* (its keyframe at the next frame's start, as every keyframe: taken here, in the middle of the frame's work, a replay
     * loading it at a frame's start ran a frame unlike the battle's; the frames before it are not written) */
    if (!R.f_written) R.blk_n = R.blk_frames = 0; /* (the battle's first frames, before the host's state: its start is this) */
    else flush_block();                          /* (a resync in the battle: its frames so far kept, a keyframe here) */
    R.key_due = 1;
    R.have_key = 0;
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

/* ---- playback: a file's battles one after another (Options > Replays' Watch; tests: TM2PC_REPLAY_PLAY=<file>) ----
 * Its first battle set up and loaded as recorded (replay_launch), its keyframe put in place at the battle's first frame,
 * then each frame's inputs from the file; each frame's cars checked against the recorded hash. The next battle: a Survival
 * round or a tournament's level the game starts itself (its first frame takes the next battle's keyframe), a Challenge
 * Match's (a playlist's next match, a Versus Tournament's stage) launched again from its results (replay_next_request).
 * The recording's end (or a battle past its last): the battle quits, as the pause menu's Quit, and Options > Replays. */
typedef struct { uint32_t hash; uint64_t mask; uint32_t v[64]; } PFrame;
typedef struct {
    uint8_t *key; size_t key_n; uint64_t key_frame;
    PFrame *fr; uint64_t first, n;
    MatchSetup match;     /* the battle's rules and game type (as the port ran it) */
    GameType type;
    int have_match, have_type, players, survival; /* players: on the recording PC; survival: a Survival run's flags */
    int live;             /* the port's Challenge Match rules on (a tournament's level: off) */
    char arena_uid[40];   /* a mod arena's mod, "" none */
    int arena_music;      /* its music (another arena's track, 1..8; 0 its own or at random) */
    struct { uint8_t *key; size_t n; uint64_t frame; } rk[16]; /* later keyframes (resyncs): each put in place at its frame */
    int nrk, rk_next;
    char names[16][32];   /* each player's name as recorded ("": none in the file, v1.1.4's) */
} PBattle;
enum { PB_MAX = 96 };
static struct {
    int tried, on;
    PBattle b[PB_MAX];
    int nb, cur;          /* the battles; the one playing (-1 none yet) */
    int started, ended;   /* this battle: its keyframe in place; 1 its recording over, 2 reported */
    uint64_t parted;      /* this battle: the first frame whose cars differed (+1), 0 none */
    uint64_t ndiff;       /* this battle: the frames whose cars differed */
    int pause_req;        /* the viewer's Start: the pause menu next */
    uint64_t checked;
    int quit;             /* the battle asked to quit (the recording over) */
    int first_battle;     /* the battle replay_launch set up: the first to play */
    int key_in;           /* this battle's keyframe in place */
    int online;           /* recorded online: the online rules while it plays (vp_online_rules) */
    char path[900];       /* its file (RESTART: again) */
    char mod_uid[MODS_MAX][40], mod_name[MODS_MAX][64]; /* the mods it was recorded with, in order */
    unsigned long long mod_fp[MODS_MAX];
    int mods;
    int vp[VP_COUNT], vp_had[VP_COUNT], vp_saved[VP_COUNT], vp_on_now; /* the Vanilla Plus values it ran with (had: in the file) */
} P;
static int launch_at; /* the battle replay_launch sets up (0, or the next after a Challenge Match's results) */
static int start_at;  /* the battle the viewer chose to start from (Options > Replays' Start from): RESTART's */
#define CB (&P.b[P.cur < 0 ? 0 : P.cur])
int replay_online(void) { return P.on && P.online; }
const char *replay_human_name(int h) /* player h's name as recorded while a replay plays (NULL: none recorded) */
{
    if (!P.on || h < 0 || h >= 16 || !P.nb) return NULL;
    const PBattle *b = &P.b[P.cur >= 0 ? P.cur : P.first_battle < P.nb ? P.first_battle : 0];
    return b->names[h][0] ? b->names[h] : NULL;
}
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
    if (on == P.vp_on_now) return;
    P.vp_on_now = on;
    for (int j = 0; j < VP_COUNT; j++) {
        if (!P.vp_had[j]) continue;
        if (on) { P.vp_saved[j] = vp_value((VpChangeId)j); vp_set((VpChangeId)j, P.vp[j]); }
        else vp_set((VpChangeId)j, P.vp_saved[j]);
    }
}
static void play_free(void)
{
    for (int i = 0; i < P.nb; i++) {
        free(P.b[i].key);
        free(P.b[i].fr);
        for (int k = 0; k < P.b[i].nrk; k++) free(P.b[i].rk[k].key);
    }
    memset(&P, 0, sizeof P);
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
    int frames_seen = 0;
    PBattle *bt = NULL;
    while (i + 5 <= (size_t)len) {
        char tag = (char)d[i];
        uint32_t n;
        memcpy(&n, d + i + 1, 4);
        const uint8_t *b = d + i + 5;
        if (i + 5 + n > (size_t)len) break;
        i += 5 + n;
        if (tag == 'H') { play_header((const char *)b, n); continue; }
        if (tag == 'B') {
            if (P.nb >= PB_MAX) break;
            bt = &P.b[P.nb++];
            frames_seen = 0;
            char t[1300];
            size_t k = n < sizeof t - 1 ? n : sizeof t - 1;
            memcpy(t, b, k);
            t[k] = 0;
            for (const char *q = strstr(t, "name "); q; q = strstr(q + 5, "name ")) {
                int h;
                char nm[32];
                if (sscanf(q, "name %d = %31[^\n]", &h, nm) == 2 && h >= 0 && h < 16) snprintf(bt->names[h], sizeof bt->names[h], "%s", nm);
            }
            const char *ph = strstr(t, "players here = "), *sv = strstr(t, "survival = "), *lv = strstr(t, "live = ");
            bt->live = lv ? atoi(lv + 7) : 1;
            bt->players = ph ? atoi(ph + 15) : 1;
            bt->survival = sv ? atoi(sv + 11) : 0;
            const char *ma = strstr(t, "mod arena = ");
            if (ma) sscanf(ma + 12, "%39s", bt->arena_uid);
            const char *mm = strstr(t, "mod music = ");
            bt->arena_music = mm ? atoi(mm + 12) : 0;
            continue;
        }
        if (!bt) continue;
        if (tag == 'M' && n == sizeof(MatchSetup)) { memcpy(&bt->match, b, n); bt->have_match = 1; continue; }
        if (tag == 'T' && n == sizeof(GameType)) { memcpy(&bt->type, b, n); bt->have_type = 1; continue; }
        if (tag == 'K' && frames_seen && n > 4 && bt->nrk < 16) { /* (a resync's: its state at its frame) */
            uint32_t fr;
            memcpy(&fr, b, 4);
            bt->rk[bt->nrk].key = malloc(n - 4);
            if (bt->rk[bt->nrk].key) {
                memcpy(bt->rk[bt->nrk].key, b + 4, n - 4);
                bt->rk[bt->nrk].n = n - 4;
                bt->rk[bt->nrk++].frame = fr;
            }
            continue;
        }
        if (tag == 'K' && !frames_seen && n > 4) { /* (the battle's start: the last keyframe before its frames) */
            free(bt->key);
            bt->key = malloc(n - 4);
            if (bt->key) memcpy(bt->key, b + 4, n - 4);
            bt->key_n = bt->key ? n - 4 : 0;
            uint32_t fr;
            memcpy(&fr, b, 4);
            bt->key_frame = fr;
        } else if (tag == 'F' && n > 12) {
            uint32_t first, count, raw;
            memcpy(&first, b, 4); memcpy(&count, b + 4, 4); memcpy(&raw, b + 8, 4);
            uint8_t *u = malloc(raw);
            mz_ulong ul = raw;
            if (!u || mz_uncompress(u, &ul, b + 12, n - 12) != MZ_OK) { free(u); continue; }
            if (!frames_seen) bt->first = first;
            frames_seen = 1;
            if (first < bt->first) { free(u); continue; }
            uint64_t need = first + count - bt->first;
            if (need > bt->n) {
                PFrame *q = realloc(bt->fr, need * sizeof *bt->fr);
                if (!q) { free(u); continue; }
                bt->fr = q;
                memset(bt->fr + bt->n, 0, (need - bt->n) * sizeof *bt->fr);
                bt->n = need;
            }
            const uint8_t *r = u;
            for (uint32_t k = 0; k < count && r + 12 <= u + ul; k++) {
                PFrame *pf = &bt->fr[first + k - bt->first];
                memcpy(&pf->hash, r, 4); memcpy(&pf->mask, r + 4, 8); r += 12;
                for (int j = 0; j < 64; j++) if (pf->mask >> j & 1) { memcpy(&pf->v[j], r, 4); r += 4; }
            }
            free(u);
        }
    }
    free(d);
    while (P.nb && (!P.b[P.nb - 1].key || !P.b[P.nb - 1].n)) { P.nb--; free(P.b[P.nb].key); free(P.b[P.nb].fr); memset(&P.b[P.nb], 0, sizeof P.b[0]); }
    P.cur = -1;
    fprintf(stderr, "replay: %s: %d battle%s\n", path, P.nb, P.nb == 1 ? "" : "s");
    return P.nb > 0;
}
int replay_playing(void) { return P.on; }
static void play_report(void);
static void play_quit(const char *why) /* the battle quits (as the pause menu's Quit): the replay's end */
{
    if (P.quit) return;
    P.quit = 1;
    fprintf(stderr, "replay: %s: the battle quits\n", why);
    guest_call(GA(0x800D181Cu), 2, 0, 0, 0);
}
/* replay_battle_frame's: a live frame's start while a replay plays */
static void play_frame(uint64_t frame)
{
    int net_state_whole_load(const uint8_t *in, size_t len);
    if (frame == 0) { /* a battle's start: the recording's first, or its next */
        if (P.started && !P.checked) return; /* (its keyframe just put in place: frame 0 again) */
        int next = !P.started ? P.first_battle : P.cur + 1;
        if (P.cur >= 0 && P.started) play_report();
        if (next >= P.nb) { play_quit("no more battles recorded"); return; }
        P.cur = next;
        P.started = 1;
        P.ended = 0;
        P.parted = P.checked = 0;
        P.ndiff = 0;
        P.quit = 0;
        P.key_in = 0;
        CB->rk_next = 0;
        if (CB->have_match) battle_match_override(&CB->match);
        if (CB->have_type) battle_type_override(&CB->type);
        play_rules(1);
    }
    if (!P.started) return;
    if (P.key_in && CB->rk_next < CB->nrk && frame == CB->rk[CB->rk_next].frame) { /* a resync's state, as the battle had it */
        int k = CB->rk_next++;
        void killcam_state_replaced(void); /* vplus/killcam.c */
        if (net_state_whole_load(CB->rk[k].key, CB->rk[k].n)) {
            killcam_state_replaced();
            if (P.online) { void four_one_view_again(void); four_one_view_again(); }
            fprintf(stderr, "replay: battle %d's resync at frame %llu in place\n", P.cur + 1, (unsigned long long)CB->rk[k].frame);
        }
        return;
    }
    if (!P.key_in) { /* the battle's keyframe at its first frame (it has its own frame: a battle joined while it was on, its
                      * keyframe the host's state's, later; until then the battle this PC loaded ran, its players still
                      * and the viewer's pad on one of them: Joodeh's 2026-12-01) */
        if (frame < 1) return;
        P.key_in = 1;
        if (!net_state_whole_load(CB->key, CB->key_n)) { fprintf(stderr, "replay: the keyframe did not load\n"); play_quit("no keyframe"); return; }
        void killcam_state_replaced(void); /* vplus/killcam.c: the snapshots from the keyframe on */
        killcam_state_replaced();
        if (P.online) { /* (its PC's views came with it: one view here, the viewer's, as a spectator's) */
            void four_one_view_again(void); /* vplus/four.c */
            four_one_view_again();
        }
        fprintf(stderr, "replay: battle %d of %d, from frame %llu%s\n", P.cur + 1, P.nb, (unsigned long long)CB->key_frame,
                P.online ? " (an online match's)" : "");
        return;
    }
    { /* the speed: R2 faster (1x, 2x, 4x), L2 slower (to half): the viewer's own pad */
        extern int rt_speed; /* main.c */
        static uint16_t prev = 0xFFFF;
        uint16_t pad = (uint16_t)~M.pad_buttons[0], pressed = (uint16_t)(pad & ~prev);
        prev = pad;
        if (pressed & 0x0008) P.pause_req = 1; /* (Start: the pause, at the game's pause check: ui/options.c) */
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
    if (done >= CB->first && done < CB->first + CB->n && killcam_rec_get(done, v, set, &hash)) {
        P.checked++;
        P.ndiff += hash != CB->fr[done - CB->first].hash;
        if (hash != CB->fr[done - CB->first].hash && !P.parted) {
            P.parted = done + 1;
            fprintf(stderr, "replay: frame %llu differs from the recording (cars %08x, recorded %08x)\n", (unsigned long long)done,
                    hash, CB->fr[done - CB->first].hash);
        }
    }
    if (frame >= CB->first + CB->n && !P.ended) {
        P.ended = 1;
        fprintf(stderr, "replay: the recording's end at frame %llu: %s\n", (unsigned long long)frame,
                P.parted ? "it differed" : "every frame as recorded");
    }
    /* (the recording stopped before the battle ended: a player left, the game was closed. A second on, the battle quits) */
    if (P.ended && frame >= CB->first + CB->n + 60 && P.cur == P.nb - 1) play_quit("the recording is over");
}
/* killcam_input's: a frame's input while a replay plays (the recorded one; Start the viewer's own) */
uint32_t replay_input(int kind, int player, uint32_t live)
{
    if (!P.on || player < 0 || player > 15 || kind < 0 || kind > 3) return live;
    /* nothing recorded for it (before the battle's keyframe, past the recording's end, a player whose input the frame
     * did not read): no one's, never the viewer's pad (Joodeh's 2026-12-01: his pad drove Roadkill while the others
     * stood still); the idle input online's (netplay_input) */
    const uint32_t idle = kind == 0 ? 0xFFFFu : kind == 1 || kind == 3 ? 4096u : 0u;
    if (!P.started || !P.key_in) return idle;
    int killcam_battle_frame(void);
    uint64_t f = (uint64_t)killcam_battle_frame();
    if (f < CB->first || f >= CB->first + CB->n) return idle;
    const PFrame *pf = &CB->fr[f - CB->first];
    uint32_t v = (pf->mask >> (4 * player + kind) & 1) ? pf->v[4 * player + kind] : idle;
    if (kind == 0) v |= 0x0008u; /* (Start never the game's: the viewer's opens the pause between the game's own steps,
                                  * replay_pause_take; seen by the game, a pause made its frame unlike the recording's) */
    return v;
}
static void play_check(void)
{
    if (P.tried) return;
    P.tried = 1;
    const char *replay_pending_path(void);
    const char *p = replay_pending_path();
    if (p && play_load(p)) { P.on = 1; snprintf(P.path, sizeof P.path, "%s", p); }
    else P.on = 0;
}
static void play_report(void)
{
    if (!P.on || P.ended == 2 || P.checked < 2) return; /* (a menu frame before it played: not its end) */
    P.ended = 2;
    { extern int rt_speed; rt_speed = 100; } /* (the results at their own pace) */
    fprintf(stderr, "replay: battle %d over: %llu frames checked, %s (%llu differed)\n", P.cur + 1,
            (unsigned long long)(P.checked > 0 ? P.checked - 1 : 0), P.parted ? "it differed" : "every frame as recorded",
            (unsigned long long)P.ndiff);
}
int replay_more_battles(void) { return P.on && P.cur >= 0 && P.cur + 1 < P.nb; } /* (ui/options.c: the results go on) */

/* Playback's start (ui/options.c's title screen): a battle of the file (launch_at: its first, or the next after a
 * Challenge Match's results) set up as it was loaded (its rules and game type over the player's, as an online joiner's;
 * the session's settings and every car's number from its keyframe's RAM), then the game's own load from there
 * (screenWorldGlobe: a Challenge Match's goes straight to the session, which loads the arena and the cars). At the
 * battle's first frame its keyframe takes the machine. Returns the screen to go to, 0 when there is nothing to play;
 * *players: the views the recording PC had */
uint32_t replay_launch(int *players)
{
    play_check();
    if (!P.on) return 0;
    if (launch_at >= P.nb) launch_at = 0; /* (a battle past its end: its first) */
    PBattle *bt = &P.b[launch_at];
    if (!bt->have_match || !bt->have_type) { P.on = 0; return 0; }
    for (int i = 0; i < P.mods; i++)
        if (mods_find(P.mod_uid[i], P.mod_fp[i]) < 0) {
            fprintf(stderr, "replay: it needs the mod %s (that version), not here\n", P.mod_name[i][0] ? P.mod_name[i] : P.mod_uid[i]);
            P.on = 0;
            return 0;
        }
    mods_online_set((const char (*)[40])P.mod_uid, P.mod_fp, P.mods); /* (exactly its mods, in its order) */
    if (bt->arena_uid[0] && !mod_arena_choose(bt->arena_uid)) { /* (a mod arena: the one it was) */
        mods_online_set(NULL, NULL, 0);
        P.on = 0;
        return 0;
    }
    void music_mod_level_next(int level); /* music/music.c */
    if (bt->arena_uid[0]) music_mod_level_next(bt->arena_music);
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
        if (!net_state_whole_peek(bt->key, bt->key_n, a, buf, part[i].n)) { fprintf(stderr, "replay: its setup could not be read\n"); P.on = 0; return 0; }
        for (uint32_t k = 0; k < part[i].n; k++) mem_w8(&M.cpu, a + k, buf[k]);
    }
    battle_match_override(&bt->match);
    battle_type_override(&bt->type);
    void ui_replay_survival_set(int v); /* ui/options.c */
    ui_replay_survival_set(bt->survival);
    P.first_battle = launch_at; /* (its first frame: this battle) */
    P.cur = -1;
    P.started = 0;
    launch_at = 0;
    /* (online: "players here" is the match's players, every PC's, up to 16; offline the PC's, up to 4) */
    int most = P.online ? 16 : 4;
    *players = bt->players < 1 ? 1 : bt->players > most ? most : bt->players;
    fprintf(stderr, "replay: battle %d set up (arena %d, %d player%s here, %s)\n", P.first_battle + 1, mem_r8(&M.cpu, GA(0x8016475Cu) + 24), *players,
            *players == 1 ? "" : "s", bt->type.name);
    return GA(0x801334E8u); /* (screenWorldGlobe) */
}
/* its end: the player's own rules again */
void replay_stop(void)
{
    if (!P.on) return;
    play_report();
    play_rules(0);
    battle_match_override(NULL);
    battle_type_override(NULL);
    void ui_replay_survival_set(int v);
    ui_replay_survival_set(0);
    mods_online_set(NULL, NULL, 0); /* (the player's own mods again) */
    if (P.online) { void humans_set_map(int n, const int8_t *slots); humans_set_map(0, NULL); } /* (every human local again) */
    P.on = 0;
    int replay_pending(void);
    if (replay_pending()) play_free(); /* (RESTART or the next battle: the file read again at the title) */
}
/* a Challenge Match's results with battles still to come (ui/options.c): the next one, launched from the title */
void replay_next_request(void)
{
    void replay_restart_request(void);
    int next = P.cur + 1;
    replay_restart_request();
    launch_at = next;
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
        if (tag == 'H' || tag == 'B' || tag == 'E' || tag == 'T' || tag == 'A') {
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
                if ((v = strstr(t, "layout = "))) sscanf(v + 9, "%39s", o->layout);
                if ((v = strstr(t, "date = "))) sscanf(v + 7, "%23[^\n]", o->date);
                if ((v = strstr(t, "online = "))) o->online = atoi(v + 9);
            } else if (tag == 'A' && o->battles > 0 && (v = strstr(t, "arena = "))) { /* (its keyframe's: the arena it was) */
                if (o->battles == 1) o->arena = atoi(v + 8);
                if (o->battles <= REPLAY_INFO_BATTLES) o->arenas[o->battles - 1] = (unsigned char)atoi(v + 8);
            } else if (tag == 'B') {
                if (!o->battles && (v = strstr(t, "arena = "))) o->arena = atoi(v + 8);
                if (o->battles < REPLAY_INFO_BATTLES && (v = strstr(t, "arena = "))) o->arenas[o->battles] = (unsigned char)atoi(v + 8);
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
    static const char *as_version; /* tests: TM2PC_TEST_REPLAY_VERSION=v9.9.9, the page as another version would show it */
    if (!as_version) as_version = getenv("TM2PC_TEST_REPLAY_VERSION") ? getenv("TM2PC_TEST_REPLAY_VERSION") : update_current();
    o->same_version = !strcmp(o->version, as_version);
    if (!o->layout[0]) snprintf(o->layout, sizeof o->layout, "%s", layout_of_version(o->version));
    int layout_same = o->layout[0] && !strcmp(o->layout, replay_layout());
    o->same_layout = o->same_version || layout_same;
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
int replay_pending(void)
{
    static int env_from; /* tests: TM2PC_REPLAY_PLAY from battle TM2PC_REPLAY_FROM (1 its first), once */
    if (!env_from && !pending_play[0] && getenv("TM2PC_REPLAY_PLAY") && !env_used && getenv("TM2PC_REPLAY_FROM")) {
        env_from = 1;
        int n = atoi(getenv("TM2PC_REPLAY_FROM")) - 1;
        launch_at = start_at = n > 0 ? n : 0;
    }
    return pending_play[0] != 0 || (getenv("TM2PC_REPLAY_PLAY") && !env_used);
}
void replay_select(const char *file) { replay_select_at(file, 0); }
void replay_select_at(const char *file, int battle)
{
    snprintf(pending_play, sizeof pending_play, "%sreplays/%s", ui_folder(), file);
    memset(&P, 0, sizeof P); /* (a new one: tried again) */
    launch_at = start_at = battle > 0 ? battle : 0;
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
    launch_at = start_at; /* (from where the viewer started it) */
}
int replay_battle_live(void) { return P.b[P.first_battle].live; } /* (ui/options.c: the launch's battle_live) */
int replay_pause_take(void) { int r = P.on && P.pause_req; P.pause_req = 0; return r; } /* (ui/options.c: the viewer's pause) */
