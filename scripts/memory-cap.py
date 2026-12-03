# Runs Packer under a cap on its committed memory (a Windows Job Object) to
# check that running out of memory ends in a reported failure, never a crash,
# a hang, or a wrong archive (D-0047). For each cap:
#   python scripts/memory-cap.py <packer.exe> <corpus> <profile> <work> <MiB>...
# creates the corpus's files with the profile under the cap; an archive made
# with exit 0 or 1 is extracted (4 GiB cap) and compared with the corpus
# manifest (SHA-256 of every file, no extra files). With "x:<profile>" the
# archive is made once without a cap and each cap applies to the extraction.
# <corpus> is a directory written by scripts/bench-corpus.py. Expected
# outcomes: exit 0 or 1 with a bit-exact restore, or exit 5 (out of memory).
import ctypes, hashlib, json, os, shutil, subprocess, sys
from ctypes import wintypes
from pathlib import Path

k32 = ctypes.WinDLL("kernel32", use_last_error=True)

class IO_COUNTERS(ctypes.Structure):
    _fields_ = [(n, ctypes.c_ulonglong) for n in ("r", "w", "o", "rb", "wb", "ob")]

class BASIC(ctypes.Structure):
    _fields_ = [("PerProcessUserTimeLimit", ctypes.c_longlong), ("PerJobUserTimeLimit", ctypes.c_longlong),
                ("LimitFlags", wintypes.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
                ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wintypes.DWORD),
                ("Affinity", ctypes.c_size_t), ("PriorityClass", wintypes.DWORD), ("SchedulingClass", wintypes.DWORD)]

class EXTENDED(ctypes.Structure):
    _fields_ = [("Basic", BASIC), ("Io", IO_COUNTERS), ("ProcessMemoryLimit", ctypes.c_size_t),
                ("JobMemoryLimit", ctypes.c_size_t), ("PeakProcessMemoryUsed", ctypes.c_size_t),
                ("PeakJobMemoryUsed", ctypes.c_size_t)]

k32.CreateJobObjectW.restype = wintypes.HANDLE
k32.OpenProcess.restype = wintypes.HANDLE

def capped(cmd, cwd, limit):
    job = k32.CreateJobObjectW(None, None)
    info = EXTENDED()
    info.Basic.LimitFlags = 0x100  # JOB_OBJECT_LIMIT_PROCESS_MEMORY
    info.ProcessMemoryLimit = limit
    if not k32.SetInformationJobObject(wintypes.HANDLE(job), 9, ctypes.byref(info), ctypes.sizeof(info)):
        sys.exit("SetInformationJobObject failed")
    p = subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=0x4)  # suspended
    if not k32.AssignProcessToJobObject(wintypes.HANDLE(job), wintypes.HANDLE(int(p._handle))):
        sys.exit("AssignProcessToJobObject failed")
    resume(p.pid)
    out = p.communicate()[0].decode(errors="replace")
    k32.CloseHandle(wintypes.HANDLE(job))
    return p.returncode, out

def resume(pid):
    ntdll = ctypes.WinDLL("ntdll")
    h = k32.OpenProcess(0x0800, False, pid)  # PROCESS_SUSPEND_RESUME
    ntdll.NtResumeProcess(wintypes.HANDLE(h))
    k32.CloseHandle(wintypes.HANDLE(h))

def matches(root, files):
    seen = 0
    for f in files:
        p = root / f["path"]
        if not p.is_file() or hashlib.sha256(p.read_bytes()).hexdigest() != f["sha256"]:
            return f"differs: {f['path']}"
        seen += 1
    n = sum(1 for q in root.rglob("*") if q.is_file())
    return "" if n == seen else f"{n - seen} extra files"

packer, corpus, profile, work = str(Path(sys.argv[1]).resolve()), Path(sys.argv[2]), sys.argv[3], Path(sys.argv[4])
files = json.loads((corpus / "manifest.json").read_text(encoding="utf-8"))["files"]
data = (corpus / "data").resolve()
top = sorted(p.name for p in data.iterdir())
work.mkdir(parents=True, exist_ok=True)
if profile.startswith("x:"):
    arc = (work / "xcap.pkra").resolve()
    if arc.exists():
        arc.unlink()
    rc, out = capped([packer, "create", str(arc), *top, "--profile", profile[2:], "--deterministic",
                      "--no-security"], data, 8 << 30)
    print(f"uncapped create exit {rc}, {arc.stat().st_size:,} bytes", flush=True)
    for mib in sys.argv[5:]:
        dest = (work / "xcap-restored").resolve()
        shutil.rmtree(dest, ignore_errors=True)
        xr, xo = capped([packer, "extract", str(arc), "--output", str(dest)], work, int(mib) << 20)
        line = f"extract limit {mib} MiB: exit {xr}"
        if xr in (0, 1):
            m = matches(dest, files)
            line += ", restored " + ("bit-exact" if not m else "WRONG: " + m)
        tail = [l for l in xo.strip().splitlines() if l.strip()]
        line += ": " + (tail[-1][-200:] if tail else "")
        print(line, flush=True)
    sys.exit(0)
for mib in sys.argv[5:]:
    arc = (work / "cap.pkra").resolve()
    dest = (work / "cap-restored").resolve()
    if arc.exists():
        arc.unlink()
    shutil.rmtree(dest, ignore_errors=True)
    rc, out = capped([packer, "create", str(arc), *top, "--profile", profile, "--deterministic", "--no-verify",
                      "--no-security"], data, int(mib) << 20)
    line = f"limit {mib} MiB: create exit {rc}"
    if rc in (0, 1):
        warnings = [l.strip() for l in out.splitlines() if "warning" in l.lower()]
        if warnings:
            line += f" ({len(warnings)} warnings, first: {warnings[0][-200:]})"
        size = arc.stat().st_size
        xr, xo = capped([packer, "extract", str(arc), "--output", str(dest)], work, 4 << 30)
        line += f", {size:,} bytes, extract exit {xr}"
        if xr == 0:
            m = matches(dest, files)
            line += ", restored " + ("bit-exact" if not m else "WRONG: " + m)
        else:
            line += ": " + xo.strip().splitlines()[-1][:200]
    else:
        tail = [l for l in out.strip().splitlines() if l.strip()]
        line += ": " + (tail[-1][:200] if tail else "")
    print(line, flush=True)
