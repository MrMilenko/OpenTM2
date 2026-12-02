"""The simulation id (net/lobby.c lobby_build_id): which builds may play each other online. Two builds get the same id
when they run the same game: the same executable recompiled (and its inventory, rebase and address map), the same
recompiler, the same port source, the same PSY-Z (its pinned commit and our patches) and the same compiler flags (the
build type, CMAKE_C_FLAGS and its build type's: a Debug build's floats may be contracted where a release's are not).
The compiler, the OS and the processor are left out: those builds' simulations are equal frame for frame
(tools/test/xos_state.py on macOS, Linux and Windows), so Windows, macOS and Linux play each other. Text files are
hashed with their line endings as LF (a Windows checkout's CRLF hashes the same).

    python tools/recomp/sim_id.py OUT_HEADER ROOT ITEM...

ITEM: a file (absolute or relative to ROOT; listed under ROOT it is named by that relative path, else by name), or
text:NAME=VALUE, a value hashed as it is (the flags, PSY-Z's commit)."""
import hashlib
import sys
from pathlib import Path

TEXT = {'.patch', '.c', '.h', '.py', '.json', '.tsv', '.txt', '.cmake', '.md'}

out, root, files = Path(sys.argv[1]), Path(sys.argv[2]).resolve(), sys.argv[3:]
entries = []
for f in files:
    if f.startswith('text:'):
        name, _, value = f[5:].partition('=')
        entries.append(('text:' + name, hashlib.sha256(' '.join(value.split()).encode()).hexdigest()))
        continue
    p = Path(f) if Path(f).is_absolute() else root / f
    if not p.is_file():
        continue
    p = p.resolve()
    try:
        name = p.relative_to(root).as_posix()
    except ValueError:
        name = p.name  # (the executable, the decomp's files: by name, wherever they are)
    data = p.read_bytes()
    if p.suffix.lower() in TEXT:
        data = data.replace(b'\r\n', b'\n')
    entries.append((name, hashlib.sha256(data).hexdigest()))
h = hashlib.sha256()
for name, digest in sorted(entries):
    h.update(('%s %s\n' % (name, digest)).encode())
sim = int(h.hexdigest()[:8], 16) or 1
text = ('/* made by tools/recomp/sim_id.py: which builds play each other online (net/lobby.c) */\n'
        '#define TM2PC_SIM_ID 0x%08Xu\n#define TM2PC_SIM_FILES %d\n' % (sim, len(entries)))
if not out.exists() or out.read_text() != text:
    out.write_text(text)
print('simulation id %08X (%d files)' % (sim, len(entries)))
