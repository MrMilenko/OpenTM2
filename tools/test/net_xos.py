"""Cross-play between machines: one side of net_lobby.py's online match (Network Play's menus, the host's server joined
by address, the match in lockstep), run headless on this machine; the other side on another machine (or OS) with the
same build's source. Each writes its state log; compare them with --compare (net_lobby.py's realignment: the joiner
starts from the host's state).

    python tools/test/net_xos.py host EXE DEVDIR OUT [--port 47200] [--secs 150] [--disc PATH]
    python tools/test/net_xos.py join EXE DEVDIR OUT --addr HOST_IP:47200 [--secs 150] [--disc PATH]
    python tools/test/net_xos.py --compare HOST_LOG JOIN_LOG

EXE: the copy inside DEVDIR (portable: its profiles, not the user's); DEVDIR set up as build/port-dev."""
import argparse
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import compare_builds as cb  # noqa: E402
import net_lobby as nl  # noqa: E402


def side(a):
    _, _, env, extra = cb.SCENARIOS['net_host']
    host = a.role == 'host'
    env = dict(env, TM2PC_NET_SCRIPT=nl.HOST if host else nl.JOIN, TM2PC_PAD1_SCRIPT=nl.P1 if host else nl.P2,
               TM2PC_NET_PORT=str(a.port), TM2PC_TEST_NO_OWN_PAGE='1', TM2PC_TEST_KILL=nl.KILLS)
    env.pop('TM2PC_NET_LOCAL', None)  # (a real network: not 127.0.0.1 only)
    if not host:
        env['TM2PC_NET_JOIN_ADDR'] = a.addr
    extra = dict(extra, CBTest={'battle': ['lives = 1']})
    cb.DEV = Path(a.dev).resolve()
    cb.dev_ini(extra.get('ini', ()), extra.get('music', ()))
    cb.profiles(extra)
    for n in ('OpenTM2.ini', 'tm2pc.ini'):
        f = cb.DEV / n
        if a.disc and f.exists():
            f.write_text(''.join('disc = %s\n' % a.disc if l.startswith('disc =') else l
                                 for l in f.read_text(encoding='utf-8').splitlines(True)), encoding='utf-8')
    ini = next(cb.DEV / n for n in ('OpenTM2.ini', 'tm2pc.ini') if (cb.DEV / n).exists())
    e = dict(os.environ, SDL_AUDIO_DRIVER='dummy', TM2PC_SEED='7', TM2PC_STATE_LOG=str(Path(a.out).resolve()),
             TM2PC_NO_PRECISE_C='1', TM2PC_NO_STATS_ASK='1')
    e.update(env)
    cmd = a.exe.split() if a.exe.endswith('.sh') else [str(Path(a.exe).resolve())]
    log = open(a.out + '.log', 'w', encoding='utf-8', errors='replace')
    p = subprocess.Popen(cmd + ['--headless', '--settings', str(ini)], cwd=cb.DEV, env=e, stdout=log, stderr=subprocess.STDOUT)
    try:
        p.wait(timeout=a.secs)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()
    log.close()
    cb.restore()
    lines = Path(a.out).read_text(errors='replace').splitlines() if Path(a.out).exists() else []
    print('%s: %d frames logged (%s)' % (a.role, len(lines), a.out))


def compare(ha_path, hb_path):
    """as net_lobby.py: each log's battle (from the frame before its first), then the states realigned"""
    logs = [nl.battle(Path(p).read_text(errors='replace').replace('\r', '').splitlines()) for p in (ha_path, hb_path)]
    ha, hb = ([l.split()[2] for l in lg] for lg in logs)
    bad = nl.realigned(ha, hb) if ha and hb else 0
    print('host battle %d frames, joiner %d frames: %s' % (len(ha), len(hb), 'no battle' if not ha or not hb else
          'EQUAL' if bad is None else 'DIFFER at host frame %d' % bad))
    return bad is None


ap = argparse.ArgumentParser()
ap.add_argument('role', nargs='?', choices=('host', 'join'))
ap.add_argument('exe', nargs='?')
ap.add_argument('dev', nargs='?')
ap.add_argument('out', nargs='?')
ap.add_argument('--addr')
ap.add_argument('--port', type=int, default=47200)
ap.add_argument('--secs', type=int, default=150)
ap.add_argument('--disc')
ap.add_argument('--compare', nargs=2)
a = ap.parse_args()
if a.compare:
    sys.exit(0 if compare(*a.compare) else 1)
side(a)
