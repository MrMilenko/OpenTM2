/* The ranked stats (v1.1.0; the plan: OpenTM2-Dev/docs/STATS_V1_1_PLAN.md; the website's files: docs/STATS_FORMAT.md
 * format 2). Every machine of a Ranked match sends the same REPORT (src/net/master.h), in parts: the rules, each
 * player's result, every kill. A match counts once most of its machines (2 at least) sent the same report, and only if
 * the rules pass the game's own judge again here (src/net/ranked.h): a changed game can't call an Unranked match
 * Ranked. Then: the cars' rows (per version, table, teams, standard), car vs car, weapons, arenas; each player's
 * numbers (FFA and team apart; a boss car's driver left out), their cars, who killed whom, and their rating (OpenSkill:
 * Weng-Lin's Plackett-Luce, its defaults). Kept on disk (tm2_ranked.db, text; each counted report also appended to
 * tm2_reports.log) and written for the website (tm2_ranked.json, tm2_players.json) with the database. */
#include "ranked_stats.h"
#include "accounts.h"
#include "master.h"
#include "ranked.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { VERS = 32, TABLES = 4, CARS = 16, ATTACKS = 14, ARENAS = 64, PEND = 64, SENDERS = 16, KILLS = 512, HIST = 50,
       P0_MAX = 1200, MIN_RANKED = 10, BOARD = 100, SAVE_MS = 30000, PEND_MS = 600000 };
/* part 0's layout from its version on (the bytes the machines must agree on, with the kills) */
enum { O_VER = 0, O_RULES = 12, O_LEVEL = 60, O_ARENA = 61, O_FP = 62, O_NAME = 70, O_SECS = 94, O_TEAM = 96, O_NK = 97,
       O_COUNT = 99, O_PLAYERS = 100 };
static const char *const table_names[TABLES] = {"main", "juggernaut", "hunted", "koth"};
static const char *const car_names[CARS] = {"Hammerhead", "Outlaw 2", "Warthog", "Mr. Grimm", "Grasshopper", "Thumper",
    "Spectre", "Roadkill", "Twister", "Axel", "Mr. Slam", "Shadow", "Sweet Tooth", "Minion", "Dark Tooth", NULL};
static const char *const attack_names[ATTACKS] = {NULL, "Machine gun", "Fire missile", "Homing missile", "Power missile",
    "Napalm", "Freeze", "Remote bomb", "Mine", "Ricochet", "Lightning", "Ram", "Special", "Other"};

typedef struct { uint32_t picks, wins, kills, deaths; uint64_t damage; } CStats;
typedef struct {
    uint32_t matches, ffa_m, ffa_w, team_m, team_w, kills, deaths;
    uint64_t damage;
    double mu, sigma;
    int nh;                    /* the rating's history: the last HIST, oldest first */
    int64_t ht[HIST];
    float hr[HIST];
} TStats;
typedef struct { int other; uint32_t kills; } Pvp;
typedef struct {
    uint8_t id[MASTER_ID_BYTES];
    TStats t[TABLES];
    CStats car[TABLES][CARS];
    Pvp *pv;                   /* whom this player killed, how often */
    int npv, cpv;
    uint32_t versus_won;       /* Versus Tournaments won */
} RPlayer;

static RPlayer *rp;
static int rp_n, rp_cap;
static int *rslot;             /* ids -> index (open addressing, RSLOTS) */
enum { RSLOTS = 1 << 18 };
static CStats car_rows[VERS][TABLES][2][2][CARS];
static uint32_t cvc[VERS][TABLES][2][2][CARS][CARS], weap[VERS][TABLES][CARS][ATTACKS], arena_m[VERS][TABLES][ARENAS];
static uint32_t versus_wins[VERS][CARS]; /* Versus Tournaments won, by the car the winner picked at the start */
static char vers[VERS][13], arena_names[ARENAS][25];
static uint8_t arena_mod[ARENAS];
static int nvers, narenas;
static struct { uint64_t matches, kills, deaths, damage; } tot;
static uint8_t alias_key[16];
static char path_db[1024], path_dir[1024];
static int dirty, written_once;
static uint32_t saved_at;

typedef struct {
    uint8_t id[MASTER_ID_BYTES];
    uint8_t parts, got, complete;
    uint8_t p0[P0_MAX];
    int p0n, nk;
    uint8_t kb[KILLS * MASTER_REPORT_KILL_BYTES];
    uint64_t h;
} Sender;
typedef struct { int used, done, kind; uint8_t key[8]; uint32_t at; Sender s[SENDERS]; int ns; } Pend; /* kind: 0 a REPORT, 1 a RECORD */
/* the records (Co-op and Survival): the best RUNS_KEPT of each table (Survival: players, difficulty; Co-op: players,
 * difficulty, level) */
enum { RUNS_KEPT = 10, RUNS_MAX = 4096 };
typedef struct {
    uint8_t what, players, diff, level, round, won, nid;
    uint32_t secs;
    int64_t date;
    uint8_t ids[4][MASTER_ID_BYTES];
    char arena[25];
} Run;
static Run runs[RUNS_MAX];
static int nruns;
static int run_better(const Run *a, const Run *b) /* a before b in its table */
{
    if (a->what == 0) {
        if (a->round != b->round) return a->round > b->round;
        if (a->won != b->won) return a->won > b->won;
        if (a->won && a->secs != b->secs) return a->secs < b->secs;
    } else if (a->secs != b->secs) return a->secs < b->secs;
    return a->date < b->date;
}
static int same_table(const Run *a, const Run *b)
{
    return a->what == b->what && a->players == b->players && a->diff == b->diff && (a->what == 0 || a->level == b->level);
}
static void run_add(const Run *r) /* kept if among its table's best */
{
    int n = 0, worst = -1;
    for (int i = 0; i < nruns; i++)
        if (same_table(&runs[i], r)) { n++; if (worst < 0 || run_better(&runs[worst], &runs[i])) worst = i; }
    if (n >= RUNS_KEPT) {
        if (!run_better(r, &runs[worst])) return;
        runs[worst] = *r;
        return;
    }
    if (nruns < RUNS_MAX) runs[nruns++] = *r;
}
static Pend *pend;

/* ---- players ---- */
static uint32_t hash_id(const uint8_t *id) { uint32_t h = 2166136261u; for (int i = 0; i < MASTER_ID_BYTES; i++) h = (h ^ id[i]) * 16777619u; return h; }
static int rfind(const uint8_t *id)
{
    for (uint32_t i = hash_id(id) % RSLOTS, k = 0; k < RSLOTS; i = (i + 1) % RSLOTS, k++) {
        if (rslot[i] < 0) return -1;
        if (!memcmp(rp[rslot[i]].id, id, MASTER_ID_BYTES)) return rslot[i];
    }
    return -1;
}
static int rget(const uint8_t *id) /* its index (made if new), -1 full */
{
    int i = rfind(id);
    if (i >= 0) return i;
    if (rp_n >= RSLOTS / 2) return -1;
    if (rp_n >= rp_cap) {
        int cap = rp_cap ? rp_cap * 2 : 1024;
        RPlayer *n = realloc(rp, sizeof *rp * (size_t)cap);
        if (!n) return -1;
        rp = n, rp_cap = cap;
    }
    RPlayer *p = &rp[rp_n];
    memset(p, 0, sizeof *p);
    memcpy(p->id, id, MASTER_ID_BYTES);
    for (int t = 0; t < TABLES; t++) p->t[t].mu = 25.0, p->t[t].sigma = 25.0 / 3.0;
    uint32_t s = hash_id(id) % RSLOTS;
    while (rslot[s] >= 0) s = (s + 1) % RSLOTS;
    rslot[s] = rp_n;
    return rp_n++;
}
static void pvp_add(RPlayer *p, int other, uint32_t n)
{
    for (int i = 0; i < p->npv; i++) if (p->pv[i].other == other) { p->pv[i].kills += n; return; }
    if (p->npv >= p->cpv) {
        int cap = p->cpv ? p->cpv * 2 : 8;
        Pvp *q = realloc(p->pv, sizeof *q * (size_t)cap);
        if (!q) return;
        p->pv = q, p->cpv = cap;
    }
    p->pv[p->npv++] = (Pvp){other, n};
}
/* the website's key and alias: from the id with a key only this master has (never the id itself) */
static uint64_t alias_of(const uint8_t *id)
{
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 16; i++) h = (h ^ alias_key[i]) * 1099511628211ull;
    for (int i = 0; i < MASTER_ID_BYTES; i++) h = (h ^ id[i]) * 1099511628211ull;
    for (int i = 0; i < 16; i++) h = (h ^ alias_key[15 - i]) * 1099511628211ull;
    return h;
}
static void player_key(const uint8_t *id, char out[9]) { snprintf(out, 9, "%08x", (unsigned)(alias_of(id) >> 32)); }
static void player_label(const uint8_t *id, char *out, size_t n, int *named)
{
    int a = accounts_find(id);
    *named = a >= 0 && accounts_show_name(a) && accounts_name(a)[0];
    if (*named) { snprintf(out, n, "%s", accounts_name(a)); return; }
    char k[9];
    player_key(id, k);
    snprintf(out, n, "Player %c%c%c%c", k[0] - (k[0] >= 'a' ? 32 : 0), k[1] - (k[1] >= 'a' ? 32 : 0), k[2] - (k[2] >= 'a' ? 32 : 0),
             k[3] - (k[3] >= 'a' ? 32 : 0));
}
static double shown_rating(const TStats *t) { return t->mu - 3 * t->sigma; }

/* ---- OpenSkill (Weng-Lin 2011, the Plackett-Luce model; openskill's defaults: mu 25, sigma 25/3, beta sigma/2,
 * kappa 0.0001, gamma sqrt(team variance) / c). teams[i]: player i's team (0..nt-1), rank[t]: team t's place (1 best) */
static void rate(int table, int n, const int *who, const int *teams, int nt, const int *rank)
{
    if (nt < 2) return;
    const double beta = 25.0 / 6.0, kappa = 0.0001;
    double mu[SENDERS], s2[SENDERS], c2 = 0;
    for (int t = 0; t < nt; t++) mu[t] = s2[t] = 0;
    for (int i = 0; i < n; i++) mu[teams[i]] += rp[who[i]].t[table].mu, s2[teams[i]] += rp[who[i]].t[table].sigma * rp[who[i]].t[table].sigma;
    for (int t = 0; t < nt; t++) c2 += s2[t] + beta * beta;
    double c = sqrt(c2), sumq[SENDERS], A[SENDERS], omega[SENDERS], delta[SENDERS];
    for (int q = 0; q < nt; q++) {
        sumq[q] = 0, A[q] = 0;
        for (int s = 0; s < nt; s++) {
            if (rank[s] >= rank[q]) sumq[q] += exp(mu[s] / c);
            if (rank[s] == rank[q]) A[q] += 1;
        }
    }
    for (int i = 0; i < nt; i++) {
        double om = 0, de = 0, e = exp(mu[i] / c);
        for (int q = 0; q < nt; q++) {
            if (rank[q] > rank[i]) continue;
            double quot = e / sumq[q];
            om += ((q == i ? 1.0 : 0.0) - quot) / A[q];
            de += quot * (1 - quot) / A[q];
        }
        double gamma = sqrt(s2[i]) / c;
        omega[i] = s2[i] / c * om;
        delta[i] = gamma * s2[i] / c2 * de;
    }
    int64_t now = (int64_t)time(NULL);
    for (int i = 0; i < n; i++) {
        TStats *ts = &rp[who[i]].t[table];
        int t = teams[i];
        double sj2 = ts->sigma * ts->sigma, share = s2[t] > 0 ? sj2 / s2[t] : 0;
        ts->mu += share * omega[t];
        double f = 1 - share * delta[t];
        ts->sigma = sqrt(sj2 * (f > kappa ? f : kappa));
        if (ts->nh == HIST) { memmove(ts->ht, ts->ht + 1, sizeof ts->ht[0] * (HIST - 1)); memmove(ts->hr, ts->hr + 1, sizeof ts->hr[0] * (HIST - 1)); ts->nh--; }
        ts->ht[ts->nh] = now, ts->hr[ts->nh] = (float)shown_rating(ts), ts->nh++;
    }
}

/* ---- a match counted ---- */
static int version_index(const uint8_t *v)
{
    char s[13] = {0};
    memcpy(s, v, 12);
    for (int i = 0; i < nvers; i++) if (!strcmp(vers[i], s)) return i;
    if (nvers >= VERS) return VERS - 1;
    snprintf(vers[nvers], sizeof vers[0], "%s", s);
    return nvers++;
}
static int arena_index(const uint8_t *name, int mod)
{
    char s[25] = {0};
    memcpy(s, name, 24);
    for (int i = 0; i < narenas; i++) if (!strcmp(arena_names[i], s) && arena_mod[i] == mod) return i;
    if (narenas >= ARENAS) return ARENAS - 1;
    snprintf(arena_names[narenas], sizeof arena_names[0], "%s", s);
    arena_mod[narenas] = (uint8_t)mod;
    return narenas++;
}
static uint32_t u16(const uint8_t *p) { return (uint32_t)(p[0] | p[1] << 8); }
/* ---- the cheat checks (the plan's pattern flags): written to tm2_flags.log for the owner to look at, never acted on by
 * themselves; impossible numbers refuse the match outright ---- */
static void flag(const char *fmt, const char *what)
{
    char path[1100];
    snprintf(path, sizeof path, "%stm2_flags.log", path_dir);
    FILE *f = fopen(path, "a");
    if (f) { fprintf(f, "%lld ", (long long)time(NULL)); fprintf(f, fmt, what); fputc('\n', f); fclose(f); }
    fprintf(stderr, "ranked: flagged: "); fprintf(stderr, fmt, what); fputc('\n', stderr);
}
enum { GROUPS = 256, GROUP_SPAN_S = 24 * 3600, GROUP_FLAG_AT = 15 };
static struct { uint64_t key; int64_t since; int n, flagged; uint8_t ids[16][MASTER_ID_BYTES]; uint32_t wins[16]; int ids_n; } groups[GROUPS];
static void group_check(const uint8_t *pl, int count) /* the same players again and again: a group's ranked matches in a day */
{
    int order[16];
    for (int i = 0; i < count; i++) order[i] = i;
    for (int i = 1; i < count; i++) /* (by id: the same group whatever the order) */
        for (int j = i; j > 0 && memcmp(pl + order[j] * MASTER_REPORT_PLAYER_BYTES, pl + order[j - 1] * MASTER_REPORT_PLAYER_BYTES,
                                        MASTER_ID_BYTES) < 0; j--) { int t = order[j]; order[j] = order[j - 1]; order[j - 1] = t; }
    uint64_t key = 1469598103934665603ull;
    for (int i = 0; i < count; i++) for (int k = 0; k < MASTER_ID_BYTES; k++) key = (key ^ pl[order[i] * MASTER_REPORT_PLAYER_BYTES + k]) * 1099511628211ull;
    int64_t now = (int64_t)time(NULL);
    int g = -1, oldest = 0;
    for (int i = 0; i < GROUPS; i++) {
        if (groups[i].n && groups[i].key == key) g = i;
        if (groups[i].since < groups[oldest].since) oldest = i;
    }
    if (g < 0 || now - groups[g].since > GROUP_SPAN_S) { /* (a new day of it) */
        g = g < 0 ? oldest : g;
        memset(&groups[g], 0, sizeof groups[g]);
        groups[g].key = key, groups[g].since = now, groups[g].ids_n = count;
        for (int i = 0; i < count; i++) memcpy(groups[g].ids[i], pl + order[i] * MASTER_REPORT_PLAYER_BYTES, MASTER_ID_BYTES);
    }
    groups[g].n++;
    for (int i = 0; i < count; i++) if (pl[order[i] * MASTER_REPORT_PLAYER_BYTES + 13]) groups[g].wins[i]++;
    if (groups[g].n < GROUP_FLAG_AT || groups[g].flagged) return;
    groups[g].flagged = 1;
    char what[600] = "";
    for (int i = 0; i < groups[g].ids_n; i++) {
        char k[9], label[64];
        int named;
        player_key(groups[g].ids[i], k);
        player_label(groups[g].ids[i], label, sizeof label, &named);
        snprintf(what + strlen(what), sizeof what - strlen(what), "%s%s (%s) %u wins", i ? ", " : "", label, k, groups[g].wins[i]);
    }
    flag("the same players, %s: 15 ranked matches together within a day (win trading or farming?)", what);
}
static int numbers_possible(const uint8_t *pl, int count, int nk) /* 0: impossible numbers (the match refused) */
{
    uint32_t kills = 0, deaths = 0;
    for (int i = 0; i < count; i++) {
        const uint8_t *e = pl + i * MASTER_REPORT_PLAYER_BYTES;
        uint32_t k = u16(e + 14), d = u16(e + 16), dmg = (uint32_t)(e[18] | e[19] << 8 | e[20] << 16 | (uint32_t)e[21] << 24);
        if (k > 255 || d > 255 || dmg > 1000000) return 0;
        kills += k, deaths += d;
    }
    (void)nk;
    /* (the listed players' kills of each other can't pass every death in the match: their deaths and the guests' and
     * computer cars' (not listed) are at least the kills of listed victims, so a sum of kills far over every death
     * counted, plus a computer car or guest each, is made up) */
    return kills <= deaths + 64;
}
static uint32_t u32(const uint8_t *p) { return (uint32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24); }
static void apply(const uint8_t *p, const uint8_t *kb, int nk)
{
    RankedRules r;
    ranked_unpack(&r, p + O_RULES);
    RankedVerdict v = ranked_judge(&r);
    if (v.table < RANK_MAIN || v.table > RANK_KOTH) {
        fprintf(stderr, "ranked: a report agreed on but not counted (%s)\n", v.why ? v.why : "records: not yet");
        return;
    }
    int t = v.table - RANK_MAIN, vi = version_index(p + O_VER), count = p[O_COUNT];
    const uint8_t *pl = p + O_PLAYERS;
    if (!numbers_possible(pl, count, nk)) { flag("a report with impossible numbers refused (%s)", vers[vi]); return; }
    group_check(pl, count);
    for (int i = 0; i < count; i++) {
        int car = pl[i * MASTER_REPORT_PLAYER_BYTES + 10];
        if (car == 13 || car == 14) v.tags |= RT_BOSS_CARS;
    }
    int teams = r.teams ? 1 : 0, std = (v.tags & ~(uint32_t)RT_TEAMS) == 0;
    uint64_t fp = 0;
    for (int k = 0; k < 8; k++) fp |= (uint64_t)p[O_FP + k] << (8 * k);
    arena_m[vi][t][arena_index(p + O_NAME, fp != 0)]++;
    tot.matches++;
    int who[SENDERS], team_of[SENDERS], rank_of_team[SENDERS], nr = 0, nt = 0, team_map[8];
    for (int k = 0; k < 8; k++) team_map[k] = -1;
    int idx_of[SENDERS]; /* each listed player's rp index (-1: a boss car's driver, left out of players' numbers) */
    for (int i = 0; i < count && i < SENDERS; i++) {
        const uint8_t *e = pl + i * MASTER_REPORT_PLAYER_BYTES;
        int car = e[10], team = e[11], rank = e[12], won = e[13] ? 1 : 0;
        uint32_t kills = u16(e + 14), deaths = u16(e + 16), damage = u32(e + 18);
        idx_of[i] = -1;
        if (car < CARS) {
            CStats *c = &car_rows[vi][t][teams][std][car];
            c->picks++, c->wins += (uint32_t)won, c->kills += kills, c->deaths += deaths, c->damage += damage;
        }
        tot.kills += kills, tot.deaths += deaths, tot.damage += damage;
        if (car == 13 || car == 14) continue; /* (a boss car's driver: the car's numbers only, the user's) */
        int x = rget(e);
        if (x < 0) continue;
        idx_of[i] = x;
        TStats *ts = &rp[x].t[t];
        ts->matches++;
        if (teams) ts->team_m++, ts->team_w += (uint32_t)won;
        else ts->ffa_m++, ts->ffa_w += (uint32_t)won;
        ts->kills += kills, ts->deaths += deaths, ts->damage += damage;
        if (car < CARS) {
            CStats *c = &rp[x].car[t][car];
            c->picks++, c->wins += (uint32_t)won, c->kills += kills, c->deaths += deaths, c->damage += damage;
        }
        /* the rating's teams: a team match by team (won: 1st, the rest 2nd), else each player alone by rank */
        int tm;
        if (teams && team < 8) {
            if (team_map[team] < 0) { team_map[team] = nt; rank_of_team[nt] = won ? 1 : 2; nt++; }
            tm = team_map[team];
        } else {
            tm = nt;
            rank_of_team[nt++] = won ? 1 : rank > 1 ? rank : 2; /* (the results' order; the winner first) */
        }
        who[nr] = x, team_of[nr] = tm, nr++;
    }
    rate(t, nr, who, team_of, nt, rank_of_team);
    for (int k = 0; k < nk; k++) { /* who killed whom */
        const uint8_t *e = kb + k * MASTER_REPORT_KILL_BYTES;
        int victim = e[0], killer = e[1], attack = e[2], vi_p = -1, ki_p = -1;
        if (killer >= 0xFE || victim >= 0xFE || killer == victim) continue;
        for (int i = 0; i < count && i < SENDERS; i++) {
            int h = pl[i * MASTER_REPORT_PLAYER_BYTES + 8];
            if (h == victim) vi_p = i;
            if (h == killer) ki_p = i;
        }
        if (vi_p < 0 || ki_p < 0) continue; /* (a guest's: no one named) */
        int kc = pl[ki_p * MASTER_REPORT_PLAYER_BYTES + 10], vc = pl[vi_p * MASTER_REPORT_PLAYER_BYTES + 10];
        if (kc < CARS && vc < CARS) cvc[vi][t][teams][std][kc][vc]++;
        if (kc < CARS && attack < ATTACKS) weap[vi][t][kc][attack]++;
        if (idx_of[ki_p] >= 0 && idx_of[vi_p] >= 0) pvp_add(&rp[idx_of[ki_p]], idx_of[vi_p], 1);
    }
    dirty = 1;
    fprintf(stderr, "ranked: a match counted (%s table, %d players, %d kills, %s)\n", table_names[t], count, nk, vers[vi]);
}

/* ---- the reports ---- */
static uint64_t fnv64(const uint8_t *b, int n, uint64_t h) { for (int i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull; return h; }
static void log_report(const uint8_t *key, const Sender *s)
{
    char path[1100];
    snprintf(path, sizeof path, "%stm2_reports.log", path_dir);
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "%lld ", (long long)time(NULL));
    for (int i = 0; i < 8; i++) fprintf(f, "%02x", key[i]);
    fputc(' ', f);
    for (int i = 0; i < s->p0n; i++) fprintf(f, "%02x", s->p0[i]);
    fputc(' ', f);
    for (int i = 0; i < s->nk * MASTER_REPORT_KILL_BYTES; i++) fprintf(f, "%02x", s->kb[i]);
    fputc('\n', f);
    fclose(f);
}
void ranked_report(const uint8_t *d, int n, uint32_t now)
{
    const int H = MASTER_ID_BYTES + MASTER_SECRET_BYTES;
    if (n < H + 11 || accounts_who(d) < 0) return;
    const uint8_t *q = d + H;
    int m = n - H, part = q[9], parts = q[10];
    if (q[8] != MASTER_REPORT_FORMAT || parts < 1 || parts > 1 + (KILLS + MASTER_REPORT_KILLS_PART - 1) / MASTER_REPORT_KILLS_PART ||
        part >= parts)
        return;
    Pend *pd = NULL, *free_one = NULL;
    for (int k = 0; k < PEND; k++) {
        if (pend[k].used && pend[k].kind == 0 && !memcmp(pend[k].key, q, 8)) pd = &pend[k];
        if (!pend[k].used && !free_one) free_one = &pend[k];
    }
    if (!pd) {
        if (!free_one) return;
        pd = free_one;
        memset(pd, 0, sizeof *pd);
        pd->used = 1, pd->at = now;
        memcpy(pd->key, q, 8);
    }
    if (pd->done) return;
    Sender *s = NULL;
    for (int k = 0; k < pd->ns && !s; k++) if (!memcmp(pd->s[k].id, d, MASTER_ID_BYTES)) s = &pd->s[k];
    if (!s) {
        if (pd->ns >= SENDERS) return;
        s = &pd->s[pd->ns++];
        memset(s, 0, sizeof *s);
        memcpy(s->id, d, MASTER_ID_BYTES);
    }
    if (s->complete) return;
    s->parts = (uint8_t)parts;
    if (part == 0) {
        if (m < 11 + O_PLAYERS) return;
        int count = q[11 + O_COUNT], len = O_PLAYERS + count * MASTER_REPORT_PLAYER_BYTES;
        if (count < 2 || count > SENDERS || m < 11 + len || len > P0_MAX) return;
        memcpy(s->p0, q + 11, (size_t)len);
        s->p0n = len;
        s->nk = (int)u16(s->p0 + O_NK);
        if (s->nk > KILLS || parts != 1 + (s->nk + MASTER_REPORT_KILLS_PART - 1) / MASTER_REPORT_KILLS_PART) { s->p0n = 0; return; }
    } else {
        if (m < 14) return;
        int from = (int)u16(q + 11), cnt = q[13];
        if (from + cnt > KILLS || m < 14 + cnt * MASTER_REPORT_KILL_BYTES) return;
        memcpy(s->kb + from * MASTER_REPORT_KILL_BYTES, q + 14, (size_t)cnt * MASTER_REPORT_KILL_BYTES);
    }
    s->got |= (uint8_t)(1u << part);
    if (!s->p0n || s->got != (uint8_t)((1u << parts) - 1)) return;
    int listed = 0; /* (the sender must be one of the match's players) */
    for (int i = 0; i < s->p0[O_COUNT]; i++) listed |= !memcmp(s->p0 + O_PLAYERS + i * MASTER_REPORT_PLAYER_BYTES, s->id, MASTER_ID_BYTES);
    if (!listed) { s->p0n = 0, s->got = 0; return; }
    s->complete = 1;
    s->h = fnv64(s->kb, s->nk * MASTER_REPORT_KILL_BYTES, fnv64(s->p0, s->p0n, 1469598103934665603ull));
    RankedRules r;
    ranked_unpack(&r, s->p0 + O_RULES);
    int agree = 0, need = r.machines / 2 + 1;
    if (need < 2) need = 2;
    for (int k = 0; k < pd->ns; k++)
        agree += pd->s[k].complete && pd->s[k].h == s->h && pd->s[k].p0n == s->p0n && !memcmp(pd->s[k].p0, s->p0, (size_t)s->p0n);
    if (agree < need) return;
    pd->done = 1;
    log_report(pd->key, s);
    apply(s->p0, s->kb, s->nk);
}

/* a RECORD: counted as a REPORT is (most of its machines, 2 at least, the same; the rules judged again here) */
void ranked_record(const uint8_t *d, int n, uint32_t now)
{
    const int H = MASTER_ID_BYTES + MASTER_SECRET_BYTES, BODY = 1 + 1 + 12 + MASTER_RULES_BYTES + 1 + 1 + 24 + 1 + 1 + 4 + 1 + 1;
    if (n < H + 8 + BODY || accounts_who(d) < 0) return;
    const uint8_t *q = d + H, *b = q + 8;
    int len = n - H - 8, count = b[BODY - 1], versus = b[1] == 2;
    if (b[0] != MASTER_REPORT_FORMAT || b[1] > 2 || count > (versus ? 16 : 4) ||
        len < BODY + count * MASTER_ID_BYTES + (versus ? count : 0) || len > P0_MAX)
        return;
    len = BODY + count * MASTER_ID_BYTES + (versus ? count : 0);
    int listed = 0;
    for (int i = 0; i < count; i++) listed |= !memcmp(b + BODY + i * MASTER_ID_BYTES, d, MASTER_ID_BYTES);
    if (!listed) return;
    Pend *pd = NULL, *free_one = NULL;
    for (int k = 0; k < PEND; k++) {
        if (pend[k].used && pend[k].kind == 1 && !memcmp(pend[k].key, q, 8)) pd = &pend[k];
        if (!pend[k].used && !free_one) free_one = &pend[k];
    }
    if (!pd) {
        if (!free_one) return;
        pd = free_one;
        memset(pd, 0, sizeof *pd);
        pd->used = 1, pd->kind = 1, pd->at = now;
        memcpy(pd->key, q, 8);
    }
    if (pd->done) return;
    for (int k = 0; k < pd->ns; k++) if (!memcmp(pd->s[k].id, d, MASTER_ID_BYTES)) return; /* (once a machine) */
    if (pd->ns >= SENDERS) return;
    Sender *s = &pd->s[pd->ns++];
    memset(s, 0, sizeof *s);
    memcpy(s->id, d, MASTER_ID_BYTES);
    memcpy(s->p0, b, (size_t)len);
    s->p0n = len, s->complete = 1;
    s->h = fnv64(b, len, 1469598103934665603ull);
    RankedRules r;
    ranked_unpack(&r, b + 14);
    int agree = 0, need = r.machines / 2 + 1;
    if (need < 2) need = 2;
    for (int k = 0; k < pd->ns; k++) agree += pd->s[k].h == s->h && pd->s[k].p0n == len && !memcmp(pd->s[k].p0, b, (size_t)len);
    if (agree < need) return;
    pd->done = 1;
    RankedVerdict v = ranked_judge(&r);
    if (versus) { /* a Versus Tournament's end: its winners (the level and round bytes' mask) and their cars */
        if (v.table != RANK_MAIN || r.kind != RK_VERSUS) { fprintf(stderr, "ranked: a Versus end agreed on but not counted (%s)\n", v.why ? v.why : "not ranked"); return; }
        const uint8_t *p = b + 14 + MASTER_RULES_BYTES, *cars = b + BODY + count * MASTER_ID_BYTES;
        unsigned mask = (unsigned)(p[1] | p[26] << 8);
        int vi = version_index(b + 2), won = 0;
        for (int i = 0; i < count; i++) {
            if (!(mask >> i & 1)) continue;
            int car = cars[i];
            if (car < CARS) versus_wins[vi][car]++;
            if (car == 13 || car == 14) continue; /* (a boss car's driver: the car's only) */
            int x = rget(b + BODY + i * MASTER_ID_BYTES);
            if (x >= 0) rp[x].versus_won++, won++;
        }
        dirty = 1;
        fprintf(stderr, "ranked: a Versus Tournament counted (%d winners)\n", won);
        return;
    }
    if (v.table != RANK_RECORDS) { fprintf(stderr, "ranked: a record agreed on but not counted (%s)\n", v.why ? v.why : "not a record"); return; }
    const uint8_t *p = b + 14 + MASTER_RULES_BYTES;
    Run run;
    memset(&run, 0, sizeof run);
    run.what = b[1], run.diff = p[0] > 2 ? 2 : p[0], run.level = p[1];
    memcpy(run.arena, p + 2, 24);
    run.round = p[26], run.won = p[27] ? 1 : 0, run.secs = u32(p + 28), run.players = p[32];
    run.nid = (uint8_t)count;
    memcpy(run.ids, b + BODY, (size_t)count * MASTER_ID_BYTES);
    run.date = (int64_t)time(NULL);
    if (run.players < 2 || run.players > 4) return;
    run_add(&run);
    dirty = 1;
    fprintf(stderr, "ranked: a record counted (%s, %d players, level %d, round %d%s, %u s)\n", run.what ? "co-op" : "survival",
            run.players, run.level, run.round, run.won ? " won" : "", run.secs);
}

/* ---- the database ---- */
static void hexs(FILE *f, const uint8_t *b, int n) { for (int i = 0; i < n; i++) fprintf(f, "%02x", b[i]); }
static int unhex(uint8_t *b, const char *s, int n)
{
    for (int i = 0; i < n; i++) { unsigned v; if (sscanf(s + 2 * i, "%2x", &v) != 1) return 0; b[i] = (uint8_t)v; }
    return 1;
}
static void save_db(void)
{
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.new", path_db);
    FILE *f = fopen(tmp, "w");
    if (!f) { fprintf(stderr, "ranked: cannot write %s\n", tmp); return; }
    fprintf(f, "# tm2_ranked (v1.1.0 stats; tools/master/ranked_stats.c). K alias key / V index version / A index mod name /\n"
               "# T matches kills deaths damage / C v t teams std car picks wins kills deaths damage / X v t teams std killer\n"
               "# victim kills / W v t car attack kills / M v t arena matches / P id / PT id t matches ffa_m ffa_w team_m team_w\n"
               "# kills deaths damage mu sigma / PH id t time rating / PC id t car picks wins kills deaths damage / PV id other kills\n");
    fprintf(f, "K "); hexs(f, alias_key, 16); fputc('\n', f);
    for (int i = 0; i < nvers; i++) fprintf(f, "V %d %s\n", i, vers[i]);
    for (int i = 0; i < narenas; i++) fprintf(f, "A %d %d %s\n", i, arena_mod[i], arena_names[i]);
    fprintf(f, "T %llu %llu %llu %llu\n", (unsigned long long)tot.matches, (unsigned long long)tot.kills, (unsigned long long)tot.deaths,
            (unsigned long long)tot.damage);
    for (int v = 0; v < nvers; v++)
        for (int t = 0; t < TABLES; t++) {
            for (int tm = 0; tm < 2; tm++)
                for (int s = 0; s < 2; s++)
                    for (int c = 0; c < CARS; c++) {
                        const CStats *x = &car_rows[v][t][tm][s][c];
                        if (x->picks) fprintf(f, "C %d %d %d %d %d %u %u %u %u %llu\n", v, t, tm, s, c, x->picks, x->wins, x->kills, x->deaths,
                                              (unsigned long long)x->damage);
                        for (int o = 0; o < CARS; o++)
                            if (cvc[v][t][tm][s][c][o]) fprintf(f, "X %d %d %d %d %d %d %u\n", v, t, tm, s, c, o, cvc[v][t][tm][s][c][o]);
                    }
            for (int c = 0; c < CARS; c++)
                for (int a = 0; a < ATTACKS; a++) if (weap[v][t][c][a]) fprintf(f, "W %d %d %d %d %u\n", v, t, c, a, weap[v][t][c][a]);
            for (int a = 0; a < narenas; a++) if (arena_m[v][t][a]) fprintf(f, "M %d %d %d %u\n", v, t, a, arena_m[v][t][a]);
        }
    for (int v = 0; v < nvers; v++)
        for (int c = 0; c < CARS; c++) if (versus_wins[v][c]) fprintf(f, "VW %d %d %u\n", v, c, versus_wins[v][c]);
    for (int i = 0; i < nruns; i++) { /* RR what players diff level round won secs date nid ids... arena */
        const Run *u = &runs[i];
        fprintf(f, "RR %d %d %d %d %d %d %u %lld %d", u->what, u->players, u->diff, u->level, u->round, u->won, u->secs, (long long)u->date, u->nid);
        for (int k = 0; k < 4; k++) { fputc(' ', f); if (k < u->nid) hexs(f, u->ids[k], MASTER_ID_BYTES); else fputc('-', f); }
        fprintf(f, " %s\n", u->arena);
    }
    char id[2 * MASTER_ID_BYTES + 1], other[2 * MASTER_ID_BYTES + 1];
    for (int i = 0; i < rp_n; i++) {
        const RPlayer *p = &rp[i];
        for (int k = 0; k < MASTER_ID_BYTES; k++) sprintf(id + 2 * k, "%02x", p->id[k]);
        fprintf(f, "P %s\n", id);
        if (p->versus_won) fprintf(f, "PW %s %u\n", id, p->versus_won);
        for (int t = 0; t < TABLES; t++) {
            const TStats *s = &p->t[t];
            if (!s->matches) continue;
            fprintf(f, "PT %s %d %u %u %u %u %u %u %u %llu %.6f %.6f\n", id, t, s->matches, s->ffa_m, s->ffa_w, s->team_m, s->team_w, s->kills,
                    s->deaths, (unsigned long long)s->damage, s->mu, s->sigma);
            for (int h = 0; h < s->nh; h++) fprintf(f, "PH %s %d %lld %.2f\n", id, t, (long long)s->ht[h], s->hr[h]);
            for (int c = 0; c < CARS; c++) {
                const CStats *x = &p->car[t][c];
                if (x->picks) fprintf(f, "PC %s %d %d %u %u %u %u %llu\n", id, t, c, x->picks, x->wins, x->kills, x->deaths, (unsigned long long)x->damage);
            }
        }
        for (int k = 0; k < p->npv; k++) {
            for (int b = 0; b < MASTER_ID_BYTES; b++) sprintf(other + 2 * b, "%02x", rp[p->pv[k].other].id[b]);
            fprintf(f, "PV %s %s %u\n", id, other, p->pv[k].kills);
        }
    }
    if (fclose(f)) return;
    remove(path_db);
    if (rename(tmp, path_db)) fprintf(stderr, "ranked: cannot write %s\n", path_db);
}
void ranked_load(const char *db_path)
{
    snprintf(path_db, sizeof path_db, "%s", db_path);
    snprintf(path_dir, sizeof path_dir, "%s", db_path);
    char *slash = strrchr(path_dir, '/'), *bslash = strrchr(path_dir, '\\');
    if (bslash > slash) slash = bslash;
    if (slash) slash[1] = 0; else path_dir[0] = 0;
    rslot = malloc(sizeof(int) * RSLOTS);
    pend = calloc(PEND, sizeof *pend);
    if (!rslot || !pend) { fprintf(stderr, "ranked: out of memory\n"); exit(1); }
    for (int i = 0; i < RSLOTS; i++) rslot[i] = -1;
    FILE *f = fopen(db_path, "r");
    int have_key = 0;
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char a[64], b[64], name[64];
            unsigned v, t, tm, s, c, o, n1, n2, n3, n4, n5, n6, n7;
            unsigned long long big;
            long long when;
            double mu, sg;
            float rt;
            uint8_t id[MASTER_ID_BYTES], id2[MASTER_ID_BYTES];
            line[strcspn(line, "\r\n")] = 0;
            if (line[0] == 'K' && sscanf(line, "K %32s", a) == 1 && unhex(alias_key, a, 16)) have_key = 1;
            else if (line[0] == 'V' && sscanf(line, "V %u %12s", &v, name) == 2 && v < VERS) { snprintf(vers[v], sizeof vers[0], "%s", name); if ((int)v >= nvers) nvers = (int)v + 1; }
            else if (line[0] == 'A' && line[1] == ' ' && sscanf(line, "A %u %u %24[^\n]", &v, &o, name) == 3 && v < ARENAS) {
                snprintf(arena_names[v], sizeof arena_names[0], "%s", name);
                arena_mod[v] = (uint8_t)o;
                if ((int)v >= narenas) narenas = (int)v + 1;
            } else if (line[0] == 'T' && sscanf(line, "T %llu %u %u %u", &big, &n1, &n2, &n3) >= 1) {
                unsigned long long k, dd, dm;
                if (sscanf(line, "T %llu %llu %llu %llu", &big, &k, &dd, &dm) == 4) tot.matches = big, tot.kills = k, tot.deaths = dd, tot.damage = dm;
            } else if (line[0] == 'C' && sscanf(line, "C %u %u %u %u %u %u %u %u %u %llu", &v, &t, &tm, &s, &c, &n1, &n2, &n3, &n4, &big) == 10 &&
                       v < VERS && t < TABLES && tm < 2 && s < 2 && c < CARS)
                car_rows[v][t][tm][s][c] = (CStats){n1, n2, n3, n4, big};
            else if (line[0] == 'X' && sscanf(line, "X %u %u %u %u %u %u %u", &v, &t, &tm, &s, &c, &o, &n1) == 7 && v < VERS && t < TABLES &&
                     tm < 2 && s < 2 && c < CARS && o < CARS)
                cvc[v][t][tm][s][c][o] = n1;
            else if (line[0] == 'W' && sscanf(line, "W %u %u %u %u %u", &v, &t, &c, &o, &n1) == 5 && v < VERS && t < TABLES && c < CARS && o < ATTACKS)
                weap[v][t][c][o] = n1;
            else if (line[0] == 'M' && sscanf(line, "M %u %u %u %u", &v, &t, &o, &n1) == 4 && v < VERS && t < TABLES && o < ARENAS)
                arena_m[v][t][o] = n1;
            else if (!strncmp(line, "P ", 2) && sscanf(line, "P %16s", a) == 1 && unhex(id, a, MASTER_ID_BYTES)) rget(id);
            else if (!strncmp(line, "VW ", 3) && sscanf(line, "VW %u %u %u", &v, &c, &n1) == 3 && v < VERS && c < CARS) versus_wins[v][c] = n1;
            else if (!strncmp(line, "PW ", 3) && sscanf(line, "PW %16s %u", a, &n1) == 2 && unhex(id, a, MASTER_ID_BYTES)) {
                int x = rget(id);
                if (x >= 0) rp[x].versus_won = n1;
            }
            else if (!strncmp(line, "PT ", 3) && sscanf(line, "PT %16s %u %u %u %u %u %u %u %u %llu %lf %lf", a, &t, &n1, &n2, &n3, &n4, &n5, &n6, &n7,
                                                        &big, &mu, &sg) == 12 && t < TABLES && unhex(id, a, MASTER_ID_BYTES)) {
                int x = rget(id);
                if (x < 0) continue;
                TStats *ts = &rp[x].t[t];
                ts->matches = n1, ts->ffa_m = n2, ts->ffa_w = n3, ts->team_m = n4, ts->team_w = n5, ts->kills = n6, ts->deaths = n7;
                ts->damage = big, ts->mu = mu, ts->sigma = sg;
            } else if (!strncmp(line, "PH ", 3) && sscanf(line, "PH %16s %u %lld %f", a, &t, &when, &rt) == 4 && t < TABLES && unhex(id, a, MASTER_ID_BYTES)) {
                int x = rget(id);
                if (x < 0 || rp[x].t[t].nh >= HIST) continue;
                TStats *ts = &rp[x].t[t];
                ts->ht[ts->nh] = when, ts->hr[ts->nh] = rt, ts->nh++;
            } else if (!strncmp(line, "PC ", 3) && sscanf(line, "PC %16s %u %u %u %u %u %u %llu", a, &t, &c, &n1, &n2, &n3, &n4, &big) == 8 &&
                       t < TABLES && c < CARS && unhex(id, a, MASTER_ID_BYTES)) {
                int x = rget(id);
                if (x >= 0) rp[x].car[t][c] = (CStats){n1, n2, n3, n4, big};
            } else if (!strncmp(line, "RR ", 3) && nruns < RUNS_MAX) {
                Run u;
                memset(&u, 0, sizeof u);
                unsigned w1, p1, d1, l1, r1, o1, s1, k1;
                long long dt;
                char i4[4][24], ar[32] = "";
                int got = sscanf(line, "RR %u %u %u %u %u %u %u %lld %u %23s %23s %23s %23s %31[^\n]", &w1, &p1, &d1, &l1, &r1, &o1, &s1, &dt,
                                 &k1, i4[0], i4[1], i4[2], i4[3], ar);
                if (got < 13 || k1 > 4) continue;
                u.what = (uint8_t)w1, u.players = (uint8_t)p1, u.diff = (uint8_t)d1, u.level = (uint8_t)l1, u.round = (uint8_t)r1;
                u.won = (uint8_t)o1, u.secs = s1, u.date = dt, u.nid = (uint8_t)k1;
                for (unsigned k = 0; k < k1; k++) unhex(u.ids[k], i4[k], MASTER_ID_BYTES);
                snprintf(u.arena, sizeof u.arena, "%s", ar);
                runs[nruns++] = u;
            } else if (!strncmp(line, "PV ", 3) && sscanf(line, "PV %16s %16s %u", a, b, &n1) == 3 && unhex(id, a, MASTER_ID_BYTES) &&
                       unhex(id2, b, MASTER_ID_BYTES)) {
                int x = rget(id), y = rget(id2);
                if (x >= 0 && y >= 0) pvp_add(&rp[x], y, n1);
            }
        }
        fclose(f);
    }
    if (!have_key) { /* (the first start: a key of its own, kept in the database) */
        FILE *u = fopen("/dev/urandom", "rb");
        int got = u && fread(alias_key, 1, 16, u) == 16;
        if (u) fclose(u);
        if (!got) { srand((unsigned)time(NULL) ^ (unsigned)clock()); for (int i = 0; i < 16; i++) alias_key[i] = (uint8_t)(rand() >> 4); }
        dirty = 1;
    }
    fprintf(stderr, "ranked: %s: %llu matches, %d players, %d versions\n", db_path, (unsigned long long)tot.matches, rp_n, nvers);
}

/* ---- the website's files ---- */
static void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') fprintf(f, "\\%c", ch);
        else if (ch < 0x20) fprintf(f, "\\u%04x", ch);
        else fputc(ch, f);
    }
    fputc('"', f);
}
static int by_rating_t;
static int by_rating(const void *a, const void *b)
{
    double x = shown_rating(&rp[*(const int *)a].t[by_rating_t]), y = shown_rating(&rp[*(const int *)b].t[by_rating_t]);
    return x < y ? 1 : x > y ? -1 : 0;
}
static int open_out(FILE **f, char *tmp, char *out, size_t n, const char *name)
{
    snprintf(out, n, "%s%s", path_dir, name);
    snprintf(tmp, n + 8, "%s.new", out);
    *f = fopen(tmp, "w");
    if (!*f) fprintf(stderr, "ranked: cannot write %s\n", tmp);
    return *f != NULL;
}
static void close_out(FILE *f, const char *tmp, const char *out)
{
    if (fclose(f)) return;
    remove(out);
    if (rename(tmp, out)) fprintf(stderr, "ranked: cannot write %s\n", out);
}
static void write_ranked(uint32_t now)
{
    FILE *f;
    char out[1100], tmp[1110];
    if (!open_out(&f, tmp, out, sizeof out, "tm2_ranked.json")) return;
    int online, servers, in_servers, players = 0;
    accounts_live(now, &online, &servers, &in_servers);
    for (int i = 0; i < rp_n; i++) {
        int any = 0;
        for (int t = 0; t < TABLES; t++) any |= rp[i].t[t].matches != 0;
        players += any;
    }
    fprintf(f, "{\n \"format\": 2,\n \"updated\": %lld,\n \"since\": \"v1.1.0\",\n \"ranked_min\": %d,\n", (long long)time(NULL),
            MIN_RANKED); /* (the leaderboards' minimum: the website's "ranked after N matches") */
    fprintf(f, " \"live\": {\"players_online\": %d, \"servers_open\": %d, \"players_in_servers\": %d},\n", online, servers, in_servers);
    fprintf(f, " \"totals\": {\"matches\": %llu, \"players\": %d, \"kills\": %llu, \"deaths\": %llu, \"damage\": %llu},\n",
            (unsigned long long)tot.matches, players, (unsigned long long)tot.kills, (unsigned long long)tot.deaths, (unsigned long long)tot.damage);
    fprintf(f, " \"versions\": [");
    for (int v = 0; v < nvers; v++) { fprintf(f, "%s", v ? ", " : ""); json_str(f, vers[v]); }
    fprintf(f, "],\n \"cars\": [");
    for (int c = 0; car_names[c]; c++) { fprintf(f, "%s{\"car\": %d, \"name\": ", c ? ", " : "", c); json_str(f, car_names[c]); fprintf(f, ", \"boss\": %s}", c >= 13 ? "true" : "false"); }
    fprintf(f, "],\n \"attacks\": [");
    for (int a = 1; a < ATTACKS; a++) { fprintf(f, "%s{\"attack\": %d, \"name\": ", a > 1 ? ", " : "", a); json_str(f, attack_names[a]); fputc('}', f); }
    fprintf(f, "],\n \"tags\": [");
    for (int b = 0; b < 15; b++) { fprintf(f, "%s", b ? ", " : ""); json_str(f, ranked_tag_names[b]); }
    fprintf(f, "],\n \"car_rows\": [");
    int first = 1;
    for (int v = 0; v < nvers; v++)
        for (int t = 0; t < TABLES; t++)
            for (int tm = 0; tm < 2; tm++)
                for (int s = 0; s < 2; s++)
                    for (int c = 0; c < CARS; c++) {
                        const CStats *x = &car_rows[v][t][tm][s][c];
                        if (!x->picks) continue;
                        fprintf(f, "%s\n  {\"v\": \"%s\", \"table\": \"%s\", \"teams\": %d, \"standard\": %d, \"car\": %d, \"picks\": %u, \"wins\": %u, "
                                   "\"kills\": %u, \"deaths\": %u, \"damage\": %llu}", first ? "" : ",", vers[v], table_names[t], tm, s, c, x->picks,
                                x->wins, x->kills, x->deaths, (unsigned long long)x->damage);
                        first = 0;
                    }
    fprintf(f, "],\n \"car_vs_car\": [");
    first = 1;
    for (int v = 0; v < nvers; v++)
        for (int t = 0; t < TABLES; t++)
            for (int tm = 0; tm < 2; tm++)
                for (int s = 0; s < 2; s++)
                    for (int c = 0; c < CARS; c++)
                        for (int o = 0; o < CARS; o++) {
                            if (!cvc[v][t][tm][s][c][o]) continue;
                            fprintf(f, "%s\n  {\"v\": \"%s\", \"table\": \"%s\", \"teams\": %d, \"standard\": %d, \"killer\": %d, \"victim\": %d, "
                                       "\"kills\": %u}", first ? "" : ",", vers[v], table_names[t], tm, s, c, o, cvc[v][t][tm][s][c][o]);
                            first = 0;
                        }
    fprintf(f, "],\n \"car_weapons\": [");
    first = 1;
    for (int v = 0; v < nvers; v++)
        for (int t = 0; t < TABLES; t++)
            for (int c = 0; c < CARS; c++)
                for (int a = 1; a < ATTACKS; a++) {
                    if (!weap[v][t][c][a]) continue;
                    fprintf(f, "%s\n  {\"v\": \"%s\", \"table\": \"%s\", \"car\": %d, \"attack\": %d, \"kills\": %u}", first ? "" : ",", vers[v],
                            table_names[t], c, a, weap[v][t][c][a]);
                    first = 0;
                }
    fprintf(f, "],\n \"versus_wins\": [");
    first = 1;
    for (int v = 0; v < nvers; v++)
        for (int c = 0; c < CARS; c++) {
            if (!versus_wins[v][c]) continue;
            fprintf(f, "%s\n  {\"v\": \"%s\", \"car\": %d, \"wins\": %u}", first ? "" : ",", vers[v], c, versus_wins[v][c]);
            first = 0;
        }
    fprintf(f, "],\n \"arenas\": [");
    first = 1;
    for (int v = 0; v < nvers; v++)
        for (int t = 0; t < TABLES; t++)
            for (int a = 0; a < narenas; a++) {
                if (!arena_m[v][t][a]) continue;
                fprintf(f, "%s\n  {\"v\": \"%s\", \"table\": \"%s\", \"arena\": ", first ? "" : ",", vers[v], table_names[t]);
                json_str(f, arena_names[a]);
                fprintf(f, ", \"mod\": %s, \"matches\": %u}", arena_mod[a] ? "true" : "false", arena_m[v][t][a]);
                first = 0;
            }
    fprintf(f, "],\n \"leaderboards\": {");
    int *list = malloc(sizeof(int) * (size_t)(rp_n ? rp_n : 1)), *fresh = malloc(sizeof(int) * (size_t)(rp_n ? rp_n : 1));
    for (int t = 0; t < TABLES; t++) {
        /* the ranked (MIN_RANKED matches or more) by rating, the best BOARD; then the newer players (1 or more), by rating,
         * BOARD more at most: never in the ranked ones' place (the website's "New" rows; the website chat's ask) */
        int n = 0, nf = 0;
        for (int i = 0; list && fresh && i < rp_n; i++) {
            if (rp[i].t[t].matches >= MIN_RANKED) list[n++] = i;
            else if (rp[i].t[t].matches) fresh[nf++] = i;
        }
        by_rating_t = t;
        if (n) qsort(list, (size_t)n, sizeof *list, by_rating);
        if (nf) qsort(fresh, (size_t)nf, sizeof *fresh, by_rating);
        if (n > BOARD) n = BOARD;
        for (int k = 0; k < nf && k < BOARD; k++) list[n + k] = fresh[k]; /* (list has room: rp_n) */
        int ranked = n;
        n += nf < BOARD ? nf : BOARD;
        fprintf(f, "%s\n  \"%s\": [", t ? "," : "", table_names[t]);
        for (int k = 0; k < n; k++) {
            const RPlayer *p = &rp[list[k]];
            const TStats *s = &p->t[t];
            char key[9], label[64];
            int named;
            player_key(p->id, key);
            player_label(p->id, label, sizeof label, &named);
            fprintf(f, "%s\n   {\"rank\": ", k ? "," : "");
            if (k < ranked) fprintf(f, "%d", k + 1); else fprintf(f, "null"); /* (a newer player: no rank yet) */
            fprintf(f, ", \"player\": \"%s\", \"label\": ", key);
            json_str(f, label);
            fprintf(f, ", \"named\": %s, \"rating\": %.1f, \"matches\": %u, \"ffa_wins\": %u, \"team_wins\": %u, \"kills\": %u, \"deaths\": %u, "
                       "\"damage\": %llu}", named ? "true" : "false", shown_rating(s), s->matches, s->ffa_w, s->team_w, s->kills, s->deaths,
                    (unsigned long long)s->damage);
        }
        fprintf(f, "]");
    }
    free(list);
    free(fresh);
    fprintf(f, "\n },\n \"records\": {");
    static const char *const diffs[3] = {"easy", "medium", "hard"};
    for (int what = 0; what < 2; what++) { /* each table: its runs, best first */
        fprintf(f, "%s\n  \"%s\": [", what ? "," : "", what ? "coop" : "survival");
        int tf = 1;
        for (int pl = 2; pl <= 4; pl++)
            for (int d = 0; d < 3; d++)
                for (int lv = what ? 1 : 0; lv <= (what ? 8 : 0); lv++) {
                    int idx[RUNS_KEPT], n = 0;
                    for (int i = 0; i < nruns && n < RUNS_KEPT; i++)
                        if (runs[i].what == what && runs[i].players == pl && runs[i].diff == d && (!what || runs[i].level == lv)) idx[n++] = i;
                    if (!n) continue;
                    for (int x = 1; x < n; x++) /* (best first) */
                        for (int y = x; y > 0 && run_better(&runs[idx[y]], &runs[idx[y - 1]]); y--) { int t = idx[y]; idx[y] = idx[y - 1]; idx[y - 1] = t; }
                    fprintf(f, "%s\n   {\"players\": %d, \"difficulty\": \"%s\"", tf ? "" : ",", pl, diffs[d]);
                    if (what) { fprintf(f, ", \"level\": %d, \"arena\": ", lv); json_str(f, runs[idx[0]].arena); }
                    fprintf(f, ", \"runs\": [");
                    for (int k = 0; k < n; k++) {
                        const Run *u = &runs[idx[k]];
                        fprintf(f, "%s{\"labels\": [", k ? ", " : "");
                        for (int j = 0; j < u->nid; j++) {
                            char label[64];
                            int named;
                            player_label(u->ids[j], label, sizeof label, &named);
                            fprintf(f, "%s", j ? ", " : "");
                            json_str(f, label);
                        }
                        fprintf(f, "]");
                        if (!what) fprintf(f, ", \"round\": %d, \"won\": %s", u->round, u->won ? "true" : "false");
                        if (what || u->won) fprintf(f, ", \"time_secs\": %u", u->secs);
                        fprintf(f, ", \"date\": %lld}", (long long)u->date);
                    }
                    fprintf(f, "]}");
                    tf = 0;
                }
        fprintf(f, "]");
    }
    fprintf(f, "\n }\n}\n");
    close_out(f, tmp, out);
}
static void write_players(void)
{
    FILE *f;
    char out[1100], tmp[1110];
    if (!open_out(&f, tmp, out, sizeof out, "tm2_players.json")) return;
    fprintf(f, "{\n \"format\": 2,\n \"updated\": %lld,\n \"players\": [", (long long)time(NULL));
    int first = 1;
    for (int i = 0; i < rp_n; i++) {
        const RPlayer *p = &rp[i];
        int any = p->versus_won != 0;
        for (int t = 0; t < TABLES; t++) any |= p->t[t].matches != 0;
        if (!any) continue;
        char key[9], label[64];
        int named;
        player_key(p->id, key);
        player_label(p->id, label, sizeof label, &named);
        fprintf(f, "%s\n  {\"player\": \"%s\", \"label\": ", first ? "" : ",", key);
        json_str(f, label);
        fprintf(f, ", \"named\": %s,\n   \"tables\": {", named ? "true" : "false");
        int tf = 1;
        for (int t = 0; t < TABLES; t++) {
            const TStats *s = &p->t[t];
            if (!s->matches) continue;
            fprintf(f, "%s\"%s\": {\"matches\": %u, \"ffa_matches\": %u, \"ffa_wins\": %u, \"team_matches\": %u, \"team_wins\": %u, \"kills\": %u, "
                       "\"deaths\": %u, \"damage\": %llu, \"rating\": %.1f, \"rating_history\": [", tf ? "" : ", ", table_names[t], s->matches, s->ffa_m,
                    s->ffa_w, s->team_m, s->team_w, s->kills, s->deaths, (unsigned long long)s->damage, shown_rating(s));
            for (int h = 0; h < s->nh; h++) fprintf(f, "%s[%lld, %.1f]", h ? ", " : "", (long long)s->ht[h], s->hr[h]);
            fprintf(f, "]}");
            tf = 0;
        }
        fprintf(f, "},\n   \"cars\": [");
        int cf = 1;
        for (int t = 0; t < TABLES; t++)
            for (int c = 0; c < CARS; c++) {
                const CStats *x = &p->car[t][c];
                if (!x->picks) continue;
                fprintf(f, "%s{\"table\": \"%s\", \"car\": %d, \"picks\": %u, \"wins\": %u, \"kills\": %u, \"deaths\": %u, \"damage\": %llu}",
                        cf ? "" : ", ", table_names[t], c, x->picks, x->wins, x->kills, x->deaths, (unsigned long long)x->damage);
                cf = 0;
            }
        fprintf(f, "]");
        int fav = -1, nem = -1; /* (whom they killed most; who killed them most) */
        uint32_t fk = 0, nk = 0;
        for (int k = 0; k < p->npv; k++) if (p->pv[k].kills > fk) fk = p->pv[k].kills, fav = p->pv[k].other;
        for (int j = 0; j < rp_n; j++)
            for (int k = 0; k < rp[j].npv; k++) if (rp[j].pv[k].other == i && rp[j].pv[k].kills > nk) nk = rp[j].pv[k].kills, nem = j;
        int who[2] = {nem, fav};
        uint32_t kills[2] = {nk, fk};
        const char *what[2] = {"nemesis", "favorite_victim"};
        for (int w = 0; w < 2; w++) {
            if (who[w] < 0) { fprintf(f, ",\n   \"%s\": null", what[w]); continue; }
            char ok[9], ol[64];
            int on;
            player_key(rp[who[w]].id, ok);
            player_label(rp[who[w]].id, ol, sizeof ol, &on);
            fprintf(f, ",\n   \"%s\": {\"player\": \"%s\", \"label\": ", what[w], ok);
            json_str(f, ol);
            fprintf(f, ", \"kills\": %u}", kills[w]);
        }
        fprintf(f, ",\n   \"versus_tournaments_won\": %u}", p->versus_won);
        first = 0;
    }
    fprintf(f, "\n ]\n}\n");
    close_out(f, tmp, out);
}

static void write_live(uint32_t now) /* tm2_live.json: the live counts alone (the website's home page asks each minute) */
{
    FILE *f;
    char out[1100], tmp[1110];
    if (!open_out(&f, tmp, out, sizeof out, "tm2_live.json")) return;
    int online, servers, in_servers;
    accounts_live(now, &online, &servers, &in_servers);
    fprintf(f, "{\"format\": 2, \"updated\": %lld, \"live\": {\"players_online\": %d, \"servers_open\": %d, \"players_in_servers\": %d}}\n",
            (long long)time(NULL), online, servers, in_servers);
    close_out(f, tmp, out);
}
/* the full reports (tm2_reports.log) kept a year (the plan's: the totals stay; the droplet's disk, 2026-11-28): the older
 * lines dropped, at the start and once a day (written to a .new file, then put in place) */
enum { REPORTS_KEEP_S = 365 * 24 * 3600 };
static void prune_reports(void)
{
    char path[1100], tmp[1110], line[8192];
    snprintf(path, sizeof path, "%stm2_reports.log", path_dir);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *in = fopen(path, "r");
    if (!in) return;
    FILE *out = fopen(tmp, "w");
    if (!out) { fclose(in); return; }
    long long cut = (long long)time(NULL) - REPORTS_KEEP_S;
    int kept = 0, dropped = 0;
    while (fgets(line, sizeof line, in)) {
        long long t = atoll(line);
        if (t && t < cut) { dropped++; continue; }
        fputs(line, out), kept++;
    }
    fclose(in);
    if (fclose(out) || !dropped) { remove(tmp); return; }
    remove(path);
    if (rename(tmp, path)) { fprintf(stderr, "ranked: cannot write %s\n", path); return; }
    fprintf(stderr, "ranked: the reports' log: %d over a year old dropped, %d kept\n", dropped, kept);
}
void ranked_flush(uint32_t now)
{
    if (dirty) save_db();
    write_ranked(now);
    write_players();
    write_live(now);
    dirty = 0;
    written_once = 1;
    saved_at = now;
}
void ranked_tick(uint32_t now)
{
    static uint32_t every;
    if (!every) every = getenv("TM2_MASTER_SAVE_MS") ? (uint32_t)atoi(getenv("TM2_MASTER_SAVE_MS")) : SAVE_MS; /* (tests: sooner) */
    for (int i = 0; i < PEND; i++) if (pend[i].used && now - pend[i].at > PEND_MS) pend[i].used = 0;
    static uint32_t pruned_at;
    static int pruned;
    if (!pruned || now - pruned_at >= 24u * 3600u * 1000u) { pruned = 1, pruned_at = now; prune_reports(); }
    if (!written_once || now - saved_at >= every) ranked_flush(now); /* (the live counts change without a match: the
                                                                      * website's files each time, the database when changed) */
}
