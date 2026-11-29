# The online stats for the website

The master servers (`tools/master`) count online matches. The website shows only the **public stats file** each
master writes, `tm2_stats.json`. It never reads the master's own database (`tm2_master.db`), which holds every
player's private key.

## What is counted

- Online matches only, each counted **once two machines report the same result** (one machine alone can't add to
  the stats).
- Modded games aren't counted. Vanilla Plus is counted (the user's rule).
- Guests (players without a player ID) aren't counted; the other players in the match still are.
- Per match: every player's car, whether they won, their kills, deaths and damage dealt.

## Where the file is

The file sits next to the database, and the master rewrites it every time it saves (at most every 30 seconds, and
only when something changed; also when the master stops):

| master | file |
|---|---|
| Droplet (systemd service `tm2-master`) | `/var/lib/tm2-master/tm2_stats.json` |
| NAS (Docker, volume `tm2-master-data`) | `/data/tm2_stats.json` inside the container |

Each master counts only the matches reported to it. Players use every master on their list, so the masters'
numbers overlap rather than add up. The website should show **one master's file** (the droplet's is the main one).
Merging them is a later decision.

Getting it to the website is the website's choice. The simplest is a static file server on the droplet (for example
Caddy or nginx) serving just this one file over HTTPS with `Access-Control-Allow-Origin: *`, which the site fetches
from the browser. A scheduled copy to the site's host also works. The master opens no web port itself.

## The format (version 1)

```json
{
  "format": 1,
  "updated": 1792733084,
  "matches": 1,
  "kills": 4,
  "deaths": 3,
  "damage": 200,
  "cars": [
    {"car": 4, "name": "Grasshopper", "matches": 1, "wins": 0, "kills": 1, "deaths": 2, "damage": 100},
    {"car": 7, "name": "Roadkill", "matches": 1, "wins": 1, "kills": 3, "deaths": 1, "damage": 100}
  ]
}
```

| field | meaning |
|---|---|
| `format` | 1. Raised if a field ever changes meaning; new fields can appear in the same version. |
| `updated` | When the file was written (Unix time, seconds). |
| `matches` | Online matches counted. |
| `kills`, `deaths`, `damage` | Totals over every counted player of every counted match (damage in health points dealt to other cars). |
| `cars` | One entry per car that has been driven in a counted match, in car-select order. A car nobody picked yet is missing. |
| `cars[].car` | The car's index (car-select order, below). |
| `cars[].name` | Its name. |
| `cars[].matches` | Matches a player drove it in (two players on the same car in one match count twice). |
| `cars[].wins` | Matches its driver won. |
| `cars[].kills`, `deaths`, `damage` | Its drivers' totals. |

Car indices: 0 Hammerhead, 1 Outlaw 2, 2 Warthog, 3 Mr. Grimm, 4 Grasshopper, 5 Thumper, 6 Spectre, 7 Roadkill,
8 Twister, 9 Axel, 10 Mr. Slam, 11 Shadow, 12 Sweet Tooth, 13 Minion, 14 Dark Tooth.

Useful figures the site can work out itself: win rate (`wins / matches`), kills per match, K/D (`kills / deaths`),
pick rate (`matches / total matches`).

## Format 2 (from v1.1.0): the ranked stats

From v1.1.0 the stats start fresh, from **Ranked** matches only (the game's lobby says RANKED or UNRANKED before a
match). Format 1 above stays as it was, with the old totals, in `tm2_stats.json`. Format 2 is two new files beside it:

| file | what |
|---|---|
| `tm2_ranked.json` | live counts, totals, the cars, car vs car, weapons, arenas, the leaderboards, the records |
| `tm2_players.json` | each ranked player's page |

Sample files with made-up numbers and names: `docs/stats-samples/` (build the pages against these; the real files
have the same shape).

### Who is named

A player is shown by **name** only if they opted in (Options > Online in the game). Everyone else is an **alias**,
such as `Player 7F3A`. Every player has a stable `player` key (4-8 hex digits, the same in both files, never the
game's private ID); `label` is what to show; `named` says which it is. Turning the opt-in off changes `label` back to
the alias, with the same key and numbers.

### Common words

- `table`: `main` (Last Car Standing, Deathmatch and Versus Tournament stages), `juggernaut`, `hunted`, `koth`.
- `teams`: 0 free-for-all, 1 a team match.
- `standard`: 1 when the match had none of the "taken away" tags (no health pickups, no shields, mod arena, boss cars,
  and the rest; see `tags`); 0 otherwise. Teams don't count against `standard` (use `teams` for that).
- `v`: the game version the match was played on. Balance changes come with versions (BALANCE_CHANGES.md), so the
  site can show "since v1.1.2" by adding up only the rows from that version on.
- Rows are **counts**: to show any mix of filters, add up the rows that match them.
- Boss cars: Dark Tooth (14) and Minion (13) driven by a player. Their matches are tagged `boss cars` (so not
  `standard`). Their drivers' own wins, K/D and rating don't count on player pages or leaderboards; the cars' rows
  have them.

### tm2_ranked.json

```json
{
  "format": 2,
  "updated": 1795000000,
  "since": "v1.1.0",
  "ranked_min": 10,
  "live": {"players_online": 23, "servers_open": 4, "players_in_servers": 11},
  "totals": {"matches": 1520, "players": 140, "kills": 22000, "deaths": 23100, "damage": 4100000},
  "versions": ["v1.1.0", "v1.1.1"],
  "cars": [{"car": 7, "name": "Roadkill", "boss": false}],
  "attacks": [{"attack": 3, "name": "Homing missile"}],
  "tags": ["no health", "no turbo"],
  "car_rows": [{"v": "v1.1.0", "table": "main", "teams": 0, "standard": 1, "car": 7,
                "picks": 40, "wins": 9, "kills": 95, "deaths": 80, "damage": 15000}],
  "car_vs_car": [{"v": "v1.1.0", "table": "main", "teams": 0, "standard": 1, "killer": 7, "victim": 8, "kills": 12}],
  "car_weapons": [{"v": "v1.1.0", "table": "main", "car": 7, "attack": 3, "kills": 30}],
  "arenas": [{"v": "v1.1.0", "table": "main", "arena": "Hong Kong", "mod": false, "matches": 210}],
  "leaderboards": {"main": [{"rank": 1, "player": "7f3a", "label": "Player 7F3A", "named": false, "rating": 31.2,
                             "matches": 120, "ffa_wins": 30, "team_wins": 12, "kills": 800, "deaths": 600, "damage": 90000}],
                   "juggernaut": [], "hunted": [], "koth": []},
  "records": {
    "survival": [{"players": 2, "difficulty": "medium",
                  "runs": [{"labels": ["Name One", "Player 1C2D"], "round": 10, "won": true, "time_secs": 1234, "date": 1794990000}]}],
    "coop": [{"players": 2, "difficulty": "medium", "level": 1, "arena": "Los Angeles",
              "runs": [{"labels": ["Name One", "Player 1C2D"], "time_secs": 301, "date": 1794990000}]}]
  }
}
```

| field | meaning |
|---|---|
| `ranked_min` | The matches in a table a player needs for a rank there (the leaderboards' minimum). |
| `live` | Right now: profiles online in the game, internet servers listed, players inside those servers. |
| `totals` | Every ranked match since `since`: matches, players with at least one, and the kills, deaths and damage. |
| `cars`, `attacks`, `tags` | Names for the numbers in the rows (car indices as in format 1; attack numbers below). |
| `car_rows` | Per version, table, teams, standard and car: `picks` (a player drove it; two on it count twice), `wins`, `kills`, `deaths`, `damage`. |
| `car_vs_car` | Kills by a car (`killer`) of another (`victim`), the same filters. The heatmap's cells. |
| `car_weapons` | A car's kills by attack. |
| `arenas` | Matches per arena (`mod`: a mod arena, by its name). |
| `versus_wins` | Versus Tournaments won, per version and car (the car the winner picked at the start): `{"v", "car", "wins"}`. Each stage also counts in `car_rows` as a `main` match; a boss round counts too (the boss's driver as Dark Tooth, so not `standard`); the podium round doesn't. |
| `leaderboards` | Each table's players: first the ranked ones (the minimum of matches in it or more), best rating first, top 100, `rank` 1, 2, 3...; then the newer players (1 or more matches), best rating first, 100 at most, `rank` null. `rating`: the OpenSkill rating shown (a careful score: higher is better). |
| `records` | Survival: the most rounds survived (`round`: 10 = all of them, then `won` is true and `time_secs` the whole run's time), best 10 per player count and difficulty. Co-op Tournament: the fastest time per level (`time_secs`), best 10 per player count, difficulty and level. `labels`: the run's players (players without an online ID are left out of the labels, but count in `players`). Only runs with the host's Ranked row on, 2 to 4 machines. |

Attack numbers: 1 Machine gun, 2 Fire missile, 3 Homing missile, 4 Power missile, 5 Napalm, 6 Freeze, 7 Remote bomb,
8 Mine, 9 Ricochet, 10 Lightning, 11 Ram, 12 Special, 13 Other (a fall, the arena, a car's own weapon).

### tm2_players.json

```json
{
  "format": 2,
  "updated": 1795000000,
  "players": [
    {"player": "7f3a", "label": "Player 7F3A", "named": false,
     "tables": {"main": {"matches": 120, "ffa_matches": 80, "ffa_wins": 30, "team_matches": 40, "team_wins": 12,
                         "kills": 800, "deaths": 600, "damage": 90000, "rating": 31.2,
                         "rating_history": [[1794000000, 25.0], [1794990000, 31.2]]}},
     "cars": [{"table": "main", "car": 7, "picks": 70, "wins": 25, "kills": 500, "deaths": 330, "damage": 60000}],
     "nemesis": {"player": "1c2d", "label": "Name One", "kills": 41},
     "favorite_victim": {"player": "9a0b", "label": "Player 9A0B", "kills": 37},
     "versus_tournaments_won": 3}
  ]
}
```

| field | meaning |
|---|---|
| `tables` | The player's numbers per table (only tables they played). FFA and team matches and wins apart (team games are won more often). `rating_history`: [Unix time, rating] after their matches, the last 50. |
| `cars` | Their numbers per car and table. |
| `nemesis` | Who killed them most; `favorite_victim`: whom they killed most. |
| `versus_tournaments_won` | Versus Tournaments they won (each stage also counts as a `main` match). |

The community's averages (for "you vs everyone") come from `tm2_ranked.json`'s rows.

## Not in the files

No private IDs or secrets, no names of players who didn't opt in, no addresses, and nothing from Unranked matches.
