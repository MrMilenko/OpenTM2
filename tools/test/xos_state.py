"""Cross-OS determinism: one of compare_builds.py's scenarios run headless (null GPU, no pacing) for N VBlanks, its
state log (TM2PC_STATE_LOG: the cars' records and the random state per frame) written to OUT. Run it with the same
inputs on each OS and compare the logs (cmp): they must be equal frame for frame.

    python tools/test/xos_state.py EXE DEVDIR SCENARIO OUT [--frames N]

--disc: the disc's path for this run (one settings template for every OS). --timeout: seconds before the run is
stopped and the game's last words printed (a run waiting in the setup window, a hang).

DEVDIR: a folder set up as build/port-dev (the settings with the disc's path, ui/, fonts/, art/, profiles/ from
build/test-fixtures)."""
import argparse
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import compare_builds as cb  # noqa: E402  (its scenarios, scripts and settings)

ap = argparse.ArgumentParser()
ap.add_argument('exe')
ap.add_argument('dev')
ap.add_argument('scenario')
ap.add_argument('out')
ap.add_argument('--frames', type=int, default=900)
ap.add_argument('--timeout', type=int, default=300)
ap.add_argument('--disc', help="the disc's .cue as this build sees it (a Windows build under Wine: Z:/...); else the settings' own")
a = ap.parse_args()

_, _, env, extra = cb.SCENARIOS[a.scenario]
cb.DEV = Path(a.dev).resolve()
cb.dev_ini(extra.get('ini', ()), extra.get('music', ()))
cb.profiles(extra)
e = dict(os.environ, SDL_AUDIO_DRIVER='dummy', TM2PC_SEED='7', TM2PC_STATE_LOG=str(Path(a.out).resolve()),
         TM2PC_NO_PRECISE_C='1', TM2PC_NO_STATS_ASK='1')
e.update(env)
if e.get('TM2PC_UI_SCRIPT', '').startswith('-,-,-,x,-,x,'):
    e['TM2PC_SIGNIN_ONE'] = '1'
if a.disc:  # (one settings template for every OS: each run's own disc path)
    for n in ('OpenTM2.ini', 'tm2pc.ini'):
        f = cb.DEV / n
        if f.exists():
            f.write_text(''.join('disc = %s\n' % a.disc if l.startswith('disc =') else l
                                 for l in f.read_text(encoding='utf-8').splitlines(True)), encoding='utf-8')
ini = next((cb.DEV / n for n in ('OpenTM2.ini', 'tm2pc.ini') if (cb.DEV / n).exists()))
try:
    r = subprocess.run([str(Path(a.exe).resolve()), '--headless', '--settings', str(ini), '--frames', str(a.frames)], cwd=cb.DEV, env=e,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace', timeout=a.timeout)
except subprocess.TimeoutExpired as t:
    cb.restore()
    out = t.stdout.decode(errors='replace') if isinstance(t.stdout, bytes) else (t.stdout or '')
    print('%s: TIMEOUT after %d s; the game said:\n%s' % (a.scenario, a.timeout, out[-3000:]))
    sys.exit(2)
cb.restore()
Path(a.out + '.log').write_text(r.stdout, encoding='utf-8')  # (what the game said: compared too when the states differ)
lines = Path(a.out).read_text().splitlines() if Path(a.out).exists() else []
print('%s: exit %d, %d frames logged' % (a.scenario, r.returncode, len(lines)))
if r.returncode:
    print(r.stdout[-2000:])
