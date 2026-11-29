"""The master's ranked stats (tools/master/ranked_stats.c) over UDP on 127.0.0.1: fake machines send REPORTs
(src/net/master.h) as the game does, and the website's files (docs/STATS_FORMAT.md format 2) are checked.
Build build/net-sim's tm2_master first.

    python tools/test/ranked_master_test.py"""
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
EXE = REPO / 'build' / 'net-sim' / 'tm2_master.exe'
WORK = REPO / 'build' / 'ranked-master-test'
PORT = 47310
CH, ID, REPORT, RECORD = 0x53, 11, 16, 17
fails = 0


def check(what, ok):
    global fails
    print(('ok   ' if ok else 'FAIL ') + what)
    fails += not ok


def rules(**kw):
    """net/ranked.h ranked_pack's 48 bytes: Twisted Metal online, 3 machines, the built-in rules"""
    r = dict(kind=0, mode=0, machines=3, cpus=0, mod_cars=0, mod_arena=0, private_server=0, lan=0, weapons=0x7F,
             ammo=[2, 2, 2, 2, 1, 2, 2], refill_any=0, infinite=0, roulette=0, energy=1 | 2 | 8, health=1, turbo=1,
             pickup_respawn=0, specials=1, special_recharge=2, special_pickups=0, special_ammo=1, hazards=7,
             destructibles=31, falloff=0, mines=0, drivers=0x3FFF, teams=0, jugg_health=200, jugg_full_heal=1,
             jugg_weapon=100, jugg_ram=100, jugg_infinite=0, jugg_force=0, jugg_invisible=0, mode_custom=0, coop_ranked=0)
    r.update(kw)
    b = bytes([r['kind'], r['mode'], r['machines'], r['cpus'], r['mod_cars'], r['mod_arena'], r['private_server'],
               r['lan'], r['weapons']] + r['ammo'] + [r['refill_any'], r['infinite'], r['roulette'], r['energy'],
              r['health'], r['turbo'], r['pickup_respawn'], r['specials'], r['special_recharge'], r['special_pickups'],
              r['special_ammo'], r['hazards'], r['destructibles'], r['falloff'], r['mines'], r['drivers'] & 255,
              r['drivers'] >> 8, r['teams'], r['jugg_health'], r['jugg_full_heal'], r['jugg_weapon'], r['jugg_ram'],
              r['jugg_infinite'], r['jugg_force'], r['jugg_invisible'], r['mode_custom'], r['coop_ranked']])
    return b + bytes(48 - len(b))


def player(pid, human, machine, car, team, rank, won, kills, deaths, damage, lives=0):
    return pid + struct.pack('<BBBBBBHHIB', human, machine, car, team, rank, won, kills, deaths, damage, lives)


def reports(key, rules_b, players, kills, arena='HONG KONG', version='v1.1.0', team=0xFF):
    """the packets' payloads after id and secret: part 0, then the kills' parts (200 a part)"""
    parts = 1 + (len(kills) + 199) // 200
    p0 = key + bytes([1, 0, parts]) + version.encode().ljust(12, b'\0') + rules_b + bytes([8, 8]) + bytes(8)
    p0 += arena.encode().ljust(24, b'\0') + struct.pack('<HBHB', 300, team, len(kills), len(players)) + b''.join(players)
    out = [p0]
    for part in range(1, parts):
        chunk = kills[(part - 1) * 200: part * 200]
        b = key + bytes([1, part, parts]) + struct.pack('<HB', (part - 1) * 200, len(chunk))
        b += b''.join(struct.pack('<BBBH', v, k, a, t) for v, k, a, t in chunk)
        out.append(b)
    return out


ids = [bytes([0x10 + i] * 8) for i in range(5)]
secrets = [bytes([0xA0 + i] * 16) for i in range(5)]
names = ['Alpha', 'Bravo', 'Charlie', 'Delta', 'Echo']


def send(sock, i, kind, payload):
    sock.sendto(bytes([CH, kind]) + ids[i] + secrets[i] + payload, ('127.0.0.1', PORT))


shutil.rmtree(WORK, ignore_errors=True)
WORK.mkdir(parents=True)
env = dict(os.environ, TM2PC_NET_LOCAL='1', TM2_MASTER_SAVE_MS='300')
master = subprocess.Popen([str(EXE), str(PORT), str(WORK / 'tm2_master.db')], env=env, stderr=subprocess.PIPE, text=True)
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
try:
    time.sleep(0.5)
    for i in range(5):  # (each profile online: Alpha and Charlie opted in to their names)
        flags = 1 if i in (0, 2) else 0
        send(sock, i, ID, names[i].encode().ljust(24, b'\0') + bytes([0, flags]))
    time.sleep(0.3)

    # 1. a free-for-all: Alpha (Roadkill) wins over Bravo (Twister) and Charlie (Axel); 3 machines all agree
    pl = [player(ids[0], 0, 0, 7, 0xFF, 1, 1, 2, 0, 300), player(ids[1], 1, 1, 8, 0xFF, 2, 0, 0, 1, 50),
          player(ids[2], 2, 2, 9, 0xFF, 3, 0, 0, 1, 20)]
    kills = [(2, 0, 3, 60), (1, 0, 9, 120)]  # (victim, killer, attack, seconds: homing, ricochet)
    rep = reports(b'MATCH001', rules(), pl, kills)
    for i in (0, 1, 2):
        for part in rep:
            send(sock, i, REPORT, part)

    # 2. only one machine reports: not counted
    rep2 = reports(b'MATCH002', rules(), pl, kills)
    for part in rep2:
        send(sock, 0, REPORT, part)

    # 3. computer cars in the rules: agreed on, not counted (the master's own judging)
    rep3 = reports(b'MATCH003', rules(cpus=2), pl, kills)
    for i in (0, 1, 2):
        for part in rep3:
            send(sock, i, REPORT, part)

    # 4. two machines say one thing, one another: 2 of 3 is most of them, counted (Bravo wins this one)
    pl4 = [player(ids[0], 0, 0, 7, 0xFF, 2, 0, 0, 1, 10), player(ids[1], 1, 1, 8, 0xFF, 1, 1, 1, 0, 200),
           player(ids[2], 2, 2, 9, 0xFF, 3, 0, 0, 0, 0)]
    good, bad = reports(b'MATCH004', rules(), pl4, [(0, 1, 1, 40)]), reports(b'MATCH004', rules(), pl, [(0, 1, 1, 40)])
    for part in good:
        send(sock, 0, REPORT, part)
    for part in bad:
        send(sock, 2, REPORT, part)
    for part in good:
        send(sock, 1, REPORT, part)

    # 5. Dark Tooth driven by Delta, with Alpha and Echo: the car counts, Delta's own numbers don't
    pl5 = [player(ids[3], 0, 0, 14, 0xFF, 1, 1, 2, 0, 500), player(ids[0], 1, 1, 7, 0xFF, 2, 0, 0, 1, 10),
           player(ids[4], 2, 2, 4, 0xFF, 3, 0, 0, 1, 10)]
    rep5 = reports(b'MATCH005', rules(), pl5, [(1, 0, 12, 30), (2, 0, 12, 50)])
    for i in (3, 0, 4):
        for part in rep5:
            send(sock, i, REPORT, part)

    # 6. a report from someone not in the match: ignored
    for part in reports(b'MATCH006', rules(), pl, kills):
        send(sock, 4, REPORT, part)
        send(sock, 3, REPORT, part)

    # 7. records: Survival (kind 2), 2 machines, the host's Ranked on. A won run (all 10 rounds, 1500 s) and a lost one
    # (round 6); a run sent by one machine only (not counted); one with Ranked off (not counted). Co-op (kind 1): level 1
    # in 300 s and in 250 s (the faster first)
    def record(key, what, kind, ranked_on, diff, level, rnd, won, secs, who, arena='LOS ANGELES', machines=2):
        b = key + bytes([1, what]) + b'v1.1.0'.ljust(12, b'\0') + rules(kind=kind, machines=machines, cpus=9, coop_ranked=ranked_on)
        b += bytes([diff, level]) + arena.encode().ljust(24, b'\0') + bytes([rnd, won]) + struct.pack('<I', secs)
        b += bytes([len(who), len(who)]) + b''.join(ids[i] for i in who)
        return b
    for key, rnd, won, secs, senders, on in ((b'SURV0001', 10, 1, 1500, (0, 1), 1), (b'SURV0002', 6, 0, 700, (0, 1), 1),
                                             (b'SURV0003', 10, 1, 900, (0,), 1), (b'SURV0004', 10, 1, 800, (0, 1), 0)):
        for i in senders:
            send(sock, i, RECORD, record(key, 0, 2, on, 1, 0, rnd, won, secs, (0, 1)))
    # 8. a Versus Tournament's end (what 2): Alpha (Roadkill) won; Bravo (Twister), Charlie (Axel); 3 machines agree
    def versus_end(key, winners, who, cars):
        b = key + bytes([1, 2]) + b'v1.1.0'.ljust(12, b'\0') + rules(kind=3, machines=3)
        b += bytes([0, winners & 255]) + bytes(24) + bytes([winners >> 8, 0]) + struct.pack('<I', 0)
        b += bytes([len(who), len(who)]) + b''.join(ids[i] for i in who) + bytes(cars)
        return b
    for i in (0, 1, 2):
        send(sock, i, RECORD, versus_end(b'VERSUS01', 1, (0, 1, 2), (7, 8, 9)))
    for key, secs in ((b'COOP0001', 300), (b'COOP0002', 250)):
        for i in (2, 3):
            send(sock, i, RECORD, record(key, 1, 1, 1, 2, 1, 0, 1, secs, (2, 3)))

    time.sleep(1.5)
    ranked = json.loads((WORK / 'tm2_ranked.json').read_text(encoding='utf-8'))
    players = json.loads((WORK / 'tm2_players.json').read_text(encoding='utf-8'))
    check('format 2, ranked after 10 matches', ranked['format'] == 2 and players['format'] == 2 and ranked['ranked_min'] == 10)
    check('three matches counted (1, 4, 5)', ranked['totals']['matches'] == 3)
    rows = {(r['car'], r['standard']): r for r in ranked['car_rows'] if r['table'] == 'main'}
    check('Roadkill: 3 picks, 1 win (standard 2, boss match 1)',
          rows[(7, 1)]['picks'] == 2 and rows[(7, 1)]['wins'] == 1 and rows[(7, 0)]['picks'] == 1)
    check("Dark Tooth's row: the boss match (not standard), its win", rows[(14, 0)]['picks'] == 1 and rows[(14, 0)]['wins'] == 1)
    cvc = {(r['killer'], r['victim']): r['kills'] for r in ranked['car_vs_car']}
    check('car vs car: Roadkill killed Axel and Twister, Twister killed Roadkill',
          cvc.get((7, 9)) == 1 and cvc.get((7, 8)) == 1 and cvc.get((8, 7)) == 1)
    wp = {(r['car'], r['attack']): r['kills'] for r in ranked['car_weapons']}
    check('weapons: Roadkill homing 1, ricochet 1; Dark Tooth special 2', wp.get((7, 3)) == 1 and wp.get((7, 9)) == 1 and wp.get((14, 12)) == 2)
    check('arena counted', any(a['arena'] == 'HONG KONG' and a['matches'] == 3 for a in ranked['arenas']))
    byname = {p['label']: p for p in players['players']}
    check('Alpha and Charlie named (opted in), Bravo an alias', 'Alpha' in byname and 'Charlie' in byname and
          not any(p['label'] == 'Bravo' for p in players['players']))
    a = byname['Alpha']['tables']['main']
    check('Alpha: 3 matches, 1 FFA win, 2 kills', a['matches'] == 3 and a['ffa_wins'] == 1 and a['kills'] == 2)
    check("Delta (Dark Tooth's driver) has no player numbers", len(players['players']) == 4)
    check('Alpha rated above Charlie', a['rating'] > byname['Charlie']['tables']['main']['rating'])
    check("Charlie's nemesis: Alpha", byname['Charlie']['nemesis'] and byname['Charlie']['nemesis']['label'] == 'Alpha')
    check('the live counts', ranked['live']['players_online'] == 5)
    check('Versus: Roadkill has 1 tournament won, Alpha too', [(r['car'], r['wins']) for r in ranked['versus_wins']] == [(7, 1)] and
          byname['Alpha']['versus_tournaments_won'] == 1 and byname['Charlie']['versus_tournaments_won'] == 0)
    surv, coop = ranked['records']['survival'], ranked['records']['coop']
    check('Survival: 2 players, medium, two runs, the won one first with its time',
          len(surv) == 1 and surv[0]['players'] == 2 and surv[0]['difficulty'] == 'medium' and len(surv[0]['runs']) == 2 and
          surv[0]['runs'][0]['won'] and surv[0]['runs'][0]['time_secs'] == 1500 and surv[0]['runs'][1]['round'] == 6 and
          'time_secs' not in surv[0]['runs'][1])
    check('Co-op: level 1, hard, 2 players, 250 s first, Charlie named',
          len(coop) == 1 and coop[0]['level'] == 1 and coop[0]['difficulty'] == 'hard' and
          [r['time_secs'] for r in coop[0]['runs']] == [250, 300] and coop[0]['runs'][0]['labels'][0] == 'Charlie' and
          coop[0]['runs'][0]['labels'][1].startswith('Player '))
    lb = ranked['leaderboards']['main']
    check('the leaderboard: every player with a match, all new (no rank under the minimum), best rating first',
          len(lb) == 4 and all(e['rank'] is None for e in lb) and lb[0]['label'] == 'Alpha' and
          [e['rating'] for e in lb] == sorted([e['rating'] for e in lb], reverse=True))
    check('no ids in the files', not any(ids[i].hex() in (WORK / f).read_text() for i in range(5)
                                         for f in ('tm2_ranked.json', 'tm2_players.json')))
    # the database read back: a restart keeps it all
    master.terminate()
    master.wait(timeout=10)
    master = subprocess.Popen([str(EXE), str(PORT), str(WORK / 'tm2_master.db')], env=env, stderr=subprocess.PIPE, text=True)
    time.sleep(1.2)
    again = json.loads((WORK / 'tm2_players.json').read_text(encoding='utf-8'))
    again_r = json.loads((WORK / 'tm2_ranked.json').read_text(encoding='utf-8'))
    check('a restart keeps the records', again_r['records'] == ranked['records'])
    check('a restart keeps the players (same keys and ratings)',
          {p['player']: p['tables']['main']['rating'] for p in again['players']} ==
          {p['player']: p['tables']['main']['rating'] for p in players['players']})
    # 9. the cheat checks: impossible numbers refused (flagged); the same three players 15 times in a day, flagged
    before = again_r['totals']['matches']
    bad = [player(ids[0], 0, 0, 7, 0xFF, 1, 1, 300, 0, 300), player(ids[1], 1, 1, 8, 0xFF, 2, 0, 0, 1, 50),
           player(ids[2], 2, 2, 9, 0xFF, 3, 0, 0, 1, 20)]
    for i in (0, 1, 2):
        for part in reports(b'MATCHBAD', rules(), bad, []):
            send(sock, i, REPORT, part)
    for m in range(15):
        rep = reports(b'GROUP%03d' % m, rules(), pl, kills)
        for i in (0, 1, 2):
            for part in rep:
                send(sock, i, REPORT, part)
        time.sleep(0.05)
    time.sleep(1.5)
    flags = (WORK / 'tm2_flags.log').read_text(encoding='utf-8') if (WORK / 'tm2_flags.log').exists() else ''
    after = json.loads((WORK / 'tm2_ranked.json').read_text(encoding='utf-8'))['totals']['matches']
    check('impossible numbers: refused and flagged', 'impossible numbers' in flags and after == before + 15)
    check('the same players 15 times in a day: flagged once, with their wins', flags.count('15 ranked matches together') == 1 and
          'Alpha' in flags and '15 wins' in flags)
finally:
    master.kill()
    print('master said:', master.stderr.read().strip().replace('\n', ' | ')[:1500])
print('all passed' if not fails else '%d FAILED' % fails)
sys.exit(1 if fails else 0)
