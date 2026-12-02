"""Cross-OS determinism: one of compare_builds.py's scenarios run headless (null GPU, no pacing) for N VBlanks, its
state log (TM2PC_STATE_LOG: the cars' records and the random state per frame) written to OUT. Run it with the same
inputs on each OS and compare the logs (cmp): they must be equal frame for frame.

    python tools/test/xos_state.py EXE DEVDIR SCENARIO OUT [--frames N]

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
ini = next((cb.DEV / n for n in ('OpenTM2.ini', 'tm2pc.ini') if (cb.DEV / n).exists()))
r = subprocess.run([str(Path(a.exe).resolve()), '--headless', '--settings', str(ini), '--frames', str(a.frames)], cwd=cb.DEV, env=e,
                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
cb.restore()
lines = Path(a.out).read_text().splitlines() if Path(a.out).exists() else []
print('%s: exit %d, %d frames logged' % (a.scenario, r.returncode, len(lines)))
if r.returncode:
    print(r.stdout[-2000:])
