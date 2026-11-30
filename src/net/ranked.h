/* Ranked or Unranked (v1.1.0's online stats; the plan: OpenTM2-Dev/docs/STATS_V1_1_PLAN.md). One judge for the game
 * (the lobby's and the browser's RANKED / UNRANKED line, the match's report) and the master servers (which run it again
 * on the rules each report carries, so a changed game can't call an Unranked match Ranked). Header only and on its own
 * (no game headers): tools/master builds it too.
 *
 * The user's rules (2026-11-28): Ranked needs 3 or more machines, no computer cars, no mod cars and a public internet server (LAN: Unranked).
 * Length (lives, kills, time, points) is always fine; taking something away from everyone (health pickups, an energy
 * attack, hazards) stays Ranked with a tag; adding or multiplying something (infinite ammo, a roulette, refills, more
 * ammo, other specials, pickup weapons off, pickups faster or slower, a secret energy attack on) makes it Unranked. Gun Game, Co-op and Survival are
 * never Ranked (Co-op and Survival: records instead); Juggernaut, Hunted and King of the Hill have tables of their own. */
#ifndef TM2_NET_RANKED_H
#define TM2_NET_RANKED_H

#include <stdint.h>
#include <string.h>

/* the game kinds (the server's) and the modes (profile/battle.h's MODE_x, the same numbers) */
enum { RK_CHALLENGE, RK_COOP, RK_SURVIVAL, RK_VERSUS };
enum { RK_MODE_LAST_CAR, RK_MODE_DEATHMATCH, RK_MODE_JUGGERNAUT, RK_MODE_GUN_GAME, RK_MODE_HUNTED, RK_MODE_KOTH };
/* where a match counts */
enum { RANK_NONE, RANK_MAIN, RANK_JUGGERNAUT, RANK_HUNTED, RANK_KOTH, RANK_RECORDS };
/* a Ranked match's tags: what was taken away (the website: "standard rules only" or every Ranked match) */
enum {
    RT_NO_HEALTH = 1u << 0, RT_NO_TURBO = 1u << 1, RT_NO_FREEZE = 1u << 2, RT_NO_MINES = 1u << 3, /* (bit 4: free) */
    RT_NO_SHIELD = 1u << 5, RT_NO_HAZARDS = 1u << 6, RT_NO_DESTRUCTIBLES = 1u << 7, RT_NO_FALL_DEATHS = 1u << 8,
    RT_MINES_STAY = 1u << 9, RT_LIMITED_CARS = 1u << 10, RT_TEAMS = 1u << 11, RT_MOD_ARENA = 1u << 12,
    RT_MODE_CUSTOM = 1u << 13, /* Juggernaut's, Hunted's or King of the Hill's own settings changed */
    RT_BOSS_CARS = 1u << 14 /* a player drives Dark Tooth or Minion (set from the match's cars, not the rules) */
};

/* the rules as they are (raw: the judge decides, here and on the master). Every field is a byte or a mask, as sent. */
typedef struct {
    uint8_t kind, mode;
    uint8_t machines;          /* machines with a player in the match (spectators' left out) */
    uint8_t cpus;              /* computer cars */
    uint8_t mod_cars;          /* a mod car can be picked (or is in) */
    uint8_t mod_arena;
    uint8_t private_server;
    uint8_t lan;               /* a LAN server (Unranked: the user's 2026-11-28; the masters may not even see it) */
    uint8_t weapons;           /* bit per pickup weapon: on (7) */
    uint8_t ammo[7];           /* per pickup weapon */
    uint8_t refill_any;        /* any weapon auto-refills */
    uint8_t infinite, roulette;
    uint8_t energy;            /* bit per energy attack: freeze, mines, napalm, shield, invisibility, volley */
    uint8_t health, turbo, pickup_respawn;
    uint8_t specials, special_recharge, special_pickups, special_ammo;
    uint8_t hazards, destructibles, falloff, mines;
    uint16_t drivers;          /* bit per car (14), bit 15: Dark Tooth off */
    uint8_t teams;
    uint8_t jugg_health, jugg_full_heal, jugg_weapon, jugg_ram, jugg_infinite, jugg_force, jugg_invisible;
    uint8_t mode_custom;       /* Hunted's or King of the Hill's own settings changed from the game's */
    uint8_t coop_ranked;       /* Co-op Tournament and Survival: the host's Ranked (off: not recorded, nothing said) */
} RankedRules;

typedef struct {
    int table;                 /* RANK_x */
    const char *why;           /* Unranked: the reason (upper case, the lobby's line); NULL when Ranked */
    uint32_t tags;             /* RT_x */
} RankedVerdict;

/* the game's own numbers (profile/battle.c battle_type_defaults; pickupAmmoTable: 2 each, remote bombs 1) */
enum { RK_WEAPONS_ALL = 0x7F, RK_ENERGY_FREEZE = 1, RK_ENERGY_MINES = 2, RK_ENERGY_NAPALM = 4, RK_ENERGY_SHIELD = 8,
       RK_ENERGY_INVISIBILITY = 16, RK_ENERGY_VOLLEY = 32, RK_ENERGY_TRADE = 64, RK_SPECIAL_NORMAL = 2, RK_HAZARDS_ALL = 7, RK_DEST_ALL = 31,
       RK_DRIVERS_ALL = 0x3FFF, RK_DRIVER_DT_OFF = 0x8000, RK_MINES_NEVER = 2 };
static const uint8_t rk_default_ammo[7] = {2, 2, 2, 2, 1, 2, 2};

static inline RankedVerdict ranked_judge(const RankedRules *r)
{
    RankedVerdict v = {RANK_NONE, NULL, 0};
#define RK_NO(reason) do { v.table = RANK_NONE; v.why = (reason); v.tags = 0; return v; } while (0)
    if (r->kind == RK_COOP || r->kind == RK_SURVIVAL) { /* their own tables (records), at the game's settings, 2+ machines,
                                                           * when the host turned Ranked on */
        if (!r->coop_ranked) return v;
        if (r->machines < 2) RK_NO("FEWER THAN 2 MACHINES");
        if (r->mod_cars) RK_NO("MOD CARS");
        if (r->private_server) RK_NO("PRIVATE SERVER");
        if (r->lan) RK_NO("LAN GAME");
        v.table = RANK_RECORDS;
        return v;
    }
    if (r->mode == RK_MODE_GUN_GAME) RK_NO("GUN GAME");
    if (r->private_server) RK_NO("PRIVATE SERVER");
    if (r->lan) RK_NO("LAN GAME");
    if (r->machines < 3) RK_NO("FEWER THAN 3 MACHINES");
    if (r->cpus) RK_NO("COMPUTER CARS");
    if (r->mod_cars) RK_NO("MOD CARS");
    if (r->energy & RK_ENERGY_TRADE) /* (weapons for health: off in the built-in types, the user's 2026-11-29) */
        RK_NO("WEAPONS FOR HEALTH");
    if (r->energy & (RK_ENERGY_VOLLEY | RK_ENERGY_INVISIBILITY | RK_ENERGY_NAPALM)) /* (the secret ones: the built-in types
                                                                       * have them off, the user's 2026-10-30) */
        RK_NO("SECRET ENERGY ATTACKS");
    if ((r->weapons & RK_WEAPONS_ALL) != RK_WEAPONS_ALL) RK_NO("WEAPON PICKUPS OFF");
    if (memcmp(r->ammo, rk_default_ammo, sizeof rk_default_ammo)) RK_NO("CUSTOM AMMO");
    if (r->refill_any || r->infinite || r->roulette) RK_NO("CUSTOM WEAPONS");
    if (r->pickup_respawn != 0) RK_NO("PICKUP SPEED");
    if (r->specials != 1 || r->special_recharge != RK_SPECIAL_NORMAL || r->special_pickups || r->special_ammo != 1)
        RK_NO("CUSTOM SPECIALS");
    /* Ranked: taken away for everyone, tagged */
    if (!r->health) v.tags |= RT_NO_HEALTH;
    if (!r->turbo) v.tags |= RT_NO_TURBO;
    if (!(r->energy & RK_ENERGY_FREEZE)) v.tags |= RT_NO_FREEZE;
    if (!(r->energy & RK_ENERGY_MINES)) v.tags |= RT_NO_MINES;
    if (!(r->energy & RK_ENERGY_SHIELD)) v.tags |= RT_NO_SHIELD;
    if ((r->hazards & RK_HAZARDS_ALL) != RK_HAZARDS_ALL) v.tags |= RT_NO_HAZARDS;
    if ((r->destructibles & RK_DEST_ALL) != RK_DEST_ALL) v.tags |= RT_NO_DESTRUCTIBLES;
    if (r->falloff != 0) v.tags |= RT_NO_FALL_DEATHS;
    /* (the mine timer, any of its settings: no note; the user's 2026-11-30. RT_MINES_STAY kept for older records) */
    if ((r->drivers & RK_DRIVERS_ALL) != RK_DRIVERS_ALL || (r->drivers & RK_DRIVER_DT_OFF)) v.tags |= RT_LIMITED_CARS;
    if (r->teams) v.tags |= RT_TEAMS;
    if (r->mod_arena) v.tags |= RT_MOD_ARENA;
    switch (r->mode) {
    case RK_MODE_LAST_CAR: case RK_MODE_DEATHMATCH: v.table = RANK_MAIN; break;
    case RK_MODE_JUGGERNAUT:
        v.table = RANK_JUGGERNAUT;
        if (r->jugg_health != 200 || r->jugg_full_heal != 1 || r->jugg_weapon != 100 || r->jugg_ram != 100 || r->jugg_infinite ||
            r->jugg_force || r->jugg_invisible)
            v.tags |= RT_MODE_CUSTOM;
        break;
    case RK_MODE_HUNTED: v.table = RANK_HUNTED; if (r->mode_custom) v.tags |= RT_MODE_CUSTOM; break;
    case RK_MODE_KOTH: v.table = RANK_KOTH; if (r->mode_custom) v.tags |= RT_MODE_CUSTOM; break;
    default: RK_NO("GAME TYPE");
    }
    if (r->kind == RK_VERSUS && r->mode != RK_MODE_LAST_CAR) RK_NO("GAME TYPE");
#undef RK_NO
    return v;
}

/* the rules as bytes (the report's, master.h MASTER_RULES_BYTES: 48, the rest 0), and back */
static inline int ranked_pack(const RankedRules *r, uint8_t out[48])
{
    uint8_t *w = out;
    memset(out, 0, 48);
    *w++ = r->kind; *w++ = r->mode; *w++ = r->machines; *w++ = r->cpus; *w++ = r->mod_cars; *w++ = r->mod_arena;
    *w++ = r->private_server; *w++ = r->lan; *w++ = r->weapons;
    for (int i = 0; i < 7; i++) *w++ = r->ammo[i];
    *w++ = r->refill_any; *w++ = r->infinite; *w++ = r->roulette; *w++ = r->energy; *w++ = r->health; *w++ = r->turbo;
    *w++ = r->pickup_respawn; *w++ = r->specials; *w++ = r->special_recharge; *w++ = r->special_pickups; *w++ = r->special_ammo;
    *w++ = r->hazards; *w++ = r->destructibles; *w++ = r->falloff; *w++ = r->mines;
    *w++ = (uint8_t)r->drivers; *w++ = (uint8_t)(r->drivers >> 8); *w++ = r->teams;
    *w++ = r->jugg_health; *w++ = r->jugg_full_heal; *w++ = r->jugg_weapon; *w++ = r->jugg_ram; *w++ = r->jugg_infinite;
    *w++ = r->jugg_force; *w++ = r->jugg_invisible; *w++ = r->mode_custom; *w++ = r->coop_ranked;
    return (int)(w - out); /* (44) */
}
static inline void ranked_unpack(RankedRules *r, const uint8_t in[48])
{
    const uint8_t *p = in;
    memset(r, 0, sizeof *r);
    r->kind = *p++; r->mode = *p++; r->machines = *p++; r->cpus = *p++; r->mod_cars = *p++; r->mod_arena = *p++;
    r->private_server = *p++; r->lan = *p++; r->weapons = *p++;
    for (int i = 0; i < 7; i++) r->ammo[i] = *p++;
    r->refill_any = *p++; r->infinite = *p++; r->roulette = *p++; r->energy = *p++; r->health = *p++; r->turbo = *p++;
    r->pickup_respawn = *p++; r->specials = *p++; r->special_recharge = *p++; r->special_pickups = *p++; r->special_ammo = *p++;
    r->hazards = *p++; r->destructibles = *p++; r->falloff = *p++; r->mines = *p++;
    r->drivers = (uint16_t)(p[0] | p[1] << 8); p += 2; r->teams = *p++;
    r->jugg_health = *p++; r->jugg_full_heal = *p++; r->jugg_weapon = *p++; r->jugg_ram = *p++; r->jugg_infinite = *p++;
    r->jugg_force = *p++; r->jugg_invisible = *p++; r->mode_custom = *p++; r->coop_ranked = *p++;
}

/* the tags' names (the website's and the log's), by bit */
static const char *const ranked_tag_names[15] = {"no health", "no turbo", "no freeze", "no mines", "",
    "no shields", "no hazards", "no destructibles", "no fall deaths", "mines stay", "limited cars", "teams",
    "mod arena", "custom mode", "boss cars"};

#endif
