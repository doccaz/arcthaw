r"""clsbridge.py - drive a FreeArc "CLS universal" helper (cls-*_x64.exe) directly.

Re-implements the protocol of CLS-<name>.dll (reverse-engineered from CLS-srep.dll):
  wrapper creates  IOEvent_<name>NN, IOCompleteEvent_<name>NN (auto-reset events)
                   IO_MapFile_<name>NN (0x100-byte pagefile mapping)
  wrapper spawns   "<dir>\<name>_x64.exe" <d|c> - - -idx=NN       (cwd = dir)
  helper fills IO map {u32 inbuf_total, u32 readmap_size, u32 writemap_size}, signals IOEvent
  wrapper SetEvent(IOComplete); opens Init_MapFile_ (prefix string), then
     <prefix>Read_MapFile_<name>NN and <prefix>Write_MapFile_<name>NN
  pump:  wait IOEvent; IO = {cmd, arg, result}
     cmd 1: helper wants `arg` input bytes -> copy to Read view @0, result = count (0 at EOF)
     cmd 2: helper has `arg` output bytes in Write view -> consume, result = arg
     cmd 3: helper quits, exit code = arg; result = 0

usage (under wine python): clsbridge.py <helper dir> <name> <d|c> <idx> <infile> <outfile>
"""
import ctypes, sys, os, struct, time
from ctypes import c_void_p as VP, c_int, c_uint, c_char_p, c_size_t, c_ushort, c_ubyte, POINTER, byref, Structure, string_at, memmove

k = ctypes.WinDLL("kernel32", use_last_error=True)
def sig(fn, res, *args):
    fn.restype = res; fn.argtypes = list(args)
sig(k.CreateEventA, VP, VP, c_int, c_int, c_char_p)
sig(k.OpenEventA, VP, c_uint, c_int, c_char_p)
sig(k.CreateFileMappingA, VP, VP, VP, c_uint, c_uint, c_uint, c_char_p)
sig(k.OpenFileMappingA, VP, c_uint, c_int, c_char_p)
sig(k.MapViewOfFile, VP, VP, c_uint, c_uint, c_uint, c_size_t)
sig(k.SetEvent, c_int, VP)
sig(k.CloseHandle, c_int, VP)
sig(k.WaitForSingleObject, c_uint, VP, c_uint)
sig(k.WaitForMultipleObjects, c_uint, c_uint, POINTER(VP), c_int, c_uint)
sig(k.GetExitCodeProcess, c_int, VP, POINTER(c_uint))
sig(k.TerminateProcess, c_int, VP, c_uint)

class STARTUPINFOA(Structure):
    _fields_ = [("cb", c_uint), ("lpReserved", c_char_p), ("lpDesktop", c_char_p), ("lpTitle", c_char_p),
                ("dwX", c_uint), ("dwY", c_uint), ("dwXSize", c_uint), ("dwYSize", c_uint),
                ("dwXCountChars", c_uint), ("dwYCountChars", c_uint), ("dwFillAttribute", c_uint),
                ("dwFlags", c_uint), ("wShowWindow", c_ushort), ("cbReserved2", c_ushort),
                ("lpReserved2", VP), ("hStdInput", VP), ("hStdOutput", VP), ("hStdError", VP)]
class PROCESS_INFORMATION(Structure):
    _fields_ = [("hProcess", VP), ("hThread", VP), ("dwProcessId", c_uint), ("dwThreadId", c_uint)]
sig(k.CreateProcessA, c_int, c_char_p, c_char_p, VP, VP, c_int, c_uint, VP, c_char_p,
    POINTER(STARTUPINFOA), POINTER(PROCESS_INFORMATION))

FILE_MAP_ALL = 0xF001F
EVENT_ALL = 0x1F0003
PAGE_READWRITE = 4

def log(*a):
    print("[bridge]", *a, file=sys.stderr, flush=True)

def main():
    hdir, name, mode, idx, inp, outp = sys.argv[1:7]
    arch = os.environ.get("CLS_ARCH", "x64")
    idx = "%02d" % int(idx)
    nm = (name + idx).encode()
    ioev = k.CreateEventA(None, 0, 0, b"IOEvent_" + nm)
    iocev = k.CreateEventA(None, 0, 0, b"IOCompleteEvent_" + nm)
    iomap = k.CreateFileMappingA(VP(-1), None, PAGE_READWRITE, 0, 0x100, b"IO_MapFile_" + nm)
    io = k.MapViewOfFile(iomap, FILE_MAP_ALL, 0, 0, 0x100)
    assert ioev and iocev and iomap and io, "object creation failed"
    # zero the IO block
    memmove(io, b"\0" * 0x100, 0x100)
    exe = os.path.join(hdir, "%s_%s.exe" % (name, arch))
    cmd = ('"%s" %s - - -idx=%s %s' % (exe, mode, idx, os.environ.get("CLS_EXTRA", ""))).rstrip().encode()
    si = STARTUPINFOA(); si.cb = ctypes.sizeof(si); si.dwFlags = 1; si.wShowWindow = 0
    pi = PROCESS_INFORMATION()
    t0 = time.time()
    ok = k.CreateProcessA(None, cmd, None, None, 0, 0x20, None, hdir.encode(), byref(si), byref(pi))
    if not ok:
        log("CreateProcess failed", ctypes.get_last_error()); return 2
    log("spawned", cmd.decode(), "pid", pi.dwProcessId)
    hs = (VP * 2)(ioev, pi.hProcess)
    r = k.WaitForMultipleObjects(2, hs, 0, 30000)
    if r != 0:
        code = c_uint(0); k.GetExitCodeProcess(pi.hProcess, byref(code))
        log("handshake failed: wait=%d exit=%s" % (r, code.value)); return 3
    inbuf, rsz, wsz = struct.unpack("<III", string_at(io, 12))
    log("helper init: inbuf_total=%d readmap=%d writemap=%d" % (inbuf, rsz, wsz))
    k.SetEvent(iocev)
    # prefix string from Init_MapFile_
    # The stock wrapper reads the namespace prefix from an Init_MapFile_ mapping that the *host* (unarc/ISDone)
    # creates; the helper itself creates Global\Read_MapFile_<name>NN / Global\Write_MapFile_<name>NN, so we use Global\.
    prefix = os.environ.get("CLS_PREFIX", "Global\\").encode()
    im = None if prefix else k.OpenFileMappingA(FILE_MAP_ALL, 0, b"Init_MapFile_")
    if im:
        iv = k.MapViewOfFile(im, FILE_MAP_ALL, 0, 0, 0x100)
        if iv:
            prefix = string_at(iv, 0x100).split(b"\0", 1)[0]
    log("init prefix: %r" % prefix)
    rm = k.OpenFileMappingA(FILE_MAP_ALL, 0, prefix + b"Read_MapFile_" + nm)
    rv = k.MapViewOfFile(rm, FILE_MAP_ALL, 0, 0, rsz) if rm else None
    wm = k.OpenFileMappingA(FILE_MAP_ALL, 0, prefix + b"Write_MapFile_" + nm)
    wv = k.MapViewOfFile(wm, FILE_MAP_ALL, 0, 0, wsz) if wm else None
    if not (rv and wv):
        log("can't open read/write mappings: rm=%s wm=%s err=%d" % (rm, wm, ctypes.get_last_error()));
        k.TerminateProcess(pi.hProcess, 1); return 4
    # "-" = stream mode (stdin/stdout pipes); otherwise files.
    if inp == "-":
        fin = sys.stdin.buffer; total = -1
    else:
        fin = open(inp, "rb", buffering=0); fin.seek(0, 2); total = fin.tell(); fin.seek(0)
    fout = sys.stdout.buffer if outp == "-" else open(outp, "wb", buffering=1 << 20)
    inpos = 0; outpos = 0; nread = 0; nwrite = 0; exitcode = None; finished = False
    rbuf = (ctypes.c_ubyte * rsz)()
    while True:
        r = k.WaitForMultipleObjects(2, hs, 0, 0xFFFFFFFF)
        if r == 1:
            code = c_uint(0); k.GetExitCodeProcess(pi.hProcess, byref(code))
            log("helper died before quit; exit=0x%x" % code.value); exitcode = -2; break
        cmdv, arg = struct.unpack("<ii", string_at(io, 8))
        if cmdv == 1:
            nread += 1
            if arg > rsz:
                log("read request %d > readmap %d" % (arg, rsz))
            if finished:
                res = -1
            else:
                mv = memoryview(rbuf)[:arg]; got = 0
                while got < arg:
                    n = fin.readinto(mv[got:])
                    if not n: break
                    got += n
                if got == arg:
                    memmove(rv, rbuf, arg); inpos += arg; res = arg
                else:
                    log("read EOF: asked %d, only %d remain (inpos=%d)" % (arg, got, inpos))
                    res = 0; finished = True   # stock wrapper: first over-read -> 0 (tail dropped), later reads -> -1
        elif cmdv == 2:
            nwrite += 1
            fout.write(string_at(wv, arg)); outpos += arg
            res = arg
        elif cmdv == 3:
            exitcode = arg; res = 0
        else:
            log("unknown cmd %d arg %d" % (cmdv, arg)); res = -1
        memmove(io + 8, struct.pack("<i", res), 4)
        k.SetEvent(iocev)
        if cmdv == 3:
            break
    fout.flush()
    if outp != "-": fout.close()
    k.WaitForSingleObject(pi.hProcess, 10000)
    code = c_uint(0); k.GetExitCodeProcess(pi.hProcess, byref(code))
    log("done: in=%d/%d out=%d reads=%d writes=%d helper_exit_arg=%s proc_exit=%d t=%.1fs" %
        (inpos, total, outpos, nread, nwrite, exitcode, code.value, time.time() - t0))
    return 0

if __name__ == "__main__":
    sys.exit(main())
