/* ranked_test.c: the Ranked / Unranked judge (src/net/ranked.h) on the rules the user decided (2026-11-28).
 *   clang -I src/net tools/test/ranked_test.c -o build/ranked_test.exe && build/ranked_test.exe */
#include <stdio.h>
#include "ranked.h"

static int fails;
static RankedRules base(void) /* Twisted Metal online, 3 machines, the built-in rules (no secret energy attacks) */
{
    RankedRules r;
    memset(&r, 0, sizeof r);
    r.kind = RK_CHALLENGE, r.mode = RK_MODE_LAST_CAR, r.machines = 3;
    r.weapons = RK_WEAPONS_ALL;
    memcpy(r.ammo, rk_default_ammo, sizeof r.ammo);
    r.energy = RK_ENERGY_FREEZE | RK_ENERGY_MINES | RK_ENERGY_SHIELD;
    r.health = r.turbo = 1;
    r.specials = 1, r.special_recharge = RK_SPECIAL_NORMAL, r.special_ammo = 1;
    r.hazards = RK_HAZARDS_ALL, r.destructibles = RK_DEST_ALL, r.drivers = RK_DRIVERS_ALL;
    r.jugg_health = 200, r.jugg_full_heal = 1, r.jugg_weapon = 100, r.jugg_ram = 100;
    return r;
}
static void expect(const char *what, RankedRules r, int table, const char *why, uint32_t tags)
{
    RankedVerdict v = ranked_judge(&r);
    int ok = v.table == table && (why ? v.why && !strcmp(v.why, why) : !v.why) && v.tags == tags;
    printf("%s %-40s table %d why %s tags %x\n", ok ? "ok  " : "FAIL", what, v.table, v.why ? v.why : "-", (unsigned)v.tags);
    fails += !ok;
}

int main(void)
{
    RankedRules r = base();
    expect("standard", r, RANK_MAIN, NULL, 0);
    r = base(); r.mode = RK_MODE_DEATHMATCH; expect("deathmatch", r, RANK_MAIN, NULL, 0);
    r = base(); r.machines = 2; expect("2 machines", r, RANK_NONE, "FEWER THAN 3 MACHINES", 0);
    r = base(); r.cpus = 1; expect("a computer car", r, RANK_NONE, "COMPUTER CARS", 0);
    r = base(); r.mod_cars = 1; expect("mod cars", r, RANK_NONE, "MOD CARS", 0);
    r = base(); r.private_server = 1; expect("private", r, RANK_NONE, "PRIVATE SERVER", 0);
    r = base(); r.lan = 1; expect("LAN", r, RANK_NONE, "LAN GAME", 0);
    r = base(); r.kind = RK_SURVIVAL; r.lan = 1; r.coop_ranked = 1; expect("survival on LAN", r, RANK_NONE, "LAN GAME", 0);
    r = base(); r.energy |= RK_ENERGY_VOLLEY; expect("Minion's volley", r, RANK_NONE, "SECRET ENERGY ATTACKS", 0);
    r = base(); r.energy |= RK_ENERGY_NAPALM; expect("napalm energy", r, RANK_NONE, "SECRET ENERGY ATTACKS", 0);
    r = base(); r.energy |= RK_ENERGY_TRADE; expect("weapons for health", r, RANK_NONE, "WEAPONS FOR HEALTH", 0);
    r = base(); r.mines = RK_MINES_NEVER; expect("mines stay (never expire)", r, RANK_MAIN, NULL, 0);
    r = base(); r.weapons &= ~4; expect("a weapon pickup off", r, RANK_NONE, "WEAPON PICKUPS OFF", 0);
    r = base(); r.ammo[0] = 3; expect("more ammo", r, RANK_NONE, "CUSTOM AMMO", 0);
    r = base(); r.infinite = 1; expect("infinite", r, RANK_NONE, "CUSTOM WEAPONS", 0);
    r = base(); r.roulette = 1; expect("roulette", r, RANK_NONE, "CUSTOM WEAPONS", 0);
    r = base(); r.refill_any = 1; expect("refill", r, RANK_NONE, "CUSTOM WEAPONS", 0);
    r = base(); r.pickup_respawn = 1; expect("pickups faster", r, RANK_NONE, "PICKUP SPEED", 0);
    r = base(); r.special_recharge = 3; expect("specials twice as fast", r, RANK_NONE, "CUSTOM SPECIALS", 0);
    r = base(); r.mode = RK_MODE_GUN_GAME; expect("gun game", r, RANK_NONE, "GUN GAME", 0);
    r = base(); r.health = 0; r.energy &= ~RK_ENERGY_SHIELD; expect("no health, no shields", r, RANK_MAIN, NULL, RT_NO_HEALTH | RT_NO_SHIELD);
    r = base(); r.hazards = 0; r.falloff = 5; r.teams = 1; expect("no hazards, no falls, teams", r, RANK_MAIN, NULL, RT_NO_HAZARDS | RT_NO_FALL_DEATHS | RT_TEAMS);
    r = base(); r.mod_arena = 1; r.drivers &= ~1; expect("mod arena, limited cars", r, RANK_MAIN, NULL, RT_MOD_ARENA | RT_LIMITED_CARS);
    r = base(); r.mode = RK_MODE_JUGGERNAUT; expect("juggernaut", r, RANK_JUGGERNAUT, NULL, 0);
    r = base(); r.mode = RK_MODE_JUGGERNAUT; r.jugg_force = 1; expect("juggernaut forced car", r, RANK_JUGGERNAUT, NULL, RT_MODE_CUSTOM);
    r = base(); r.mode = RK_MODE_HUNTED; expect("hunted", r, RANK_HUNTED, NULL, 0);
    r = base(); r.mode = RK_MODE_KOTH; r.mode_custom = 1; expect("king of the hill, 3 hills", r, RANK_KOTH, NULL, RT_MODE_CUSTOM);
    r = base(); r.kind = RK_VERSUS; expect("versus", r, RANK_MAIN, NULL, 0);
    r = base(); r.kind = RK_VERSUS; r.cpus = 3; expect("versus with computer cars", r, RANK_NONE, "COMPUTER CARS", 0);
    r = base(); r.kind = RK_SURVIVAL; r.machines = 2; r.cpus = 9; r.coop_ranked = 1; expect("survival, 2 machines", r, RANK_RECORDS, NULL, 0);
    r = base(); r.kind = RK_SURVIVAL; r.machines = 2; expect("survival, Ranked off", r, RANK_NONE, NULL, 0);
    r = base(); r.kind = RK_COOP; r.machines = 1; r.coop_ranked = 1; expect("co-op, 1 machine", r, RANK_NONE, "FEWER THAN 2 MACHINES", 0);
    printf("%s\n", fails ? "SOME FAILED" : "all passed");
    return fails != 0;
}
