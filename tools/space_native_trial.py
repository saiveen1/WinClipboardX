"""P37: only aggregate measurements cross the native ABI. No clipboard, paths or IDs in reports."""
import ctypes as ct
from hashlib import sha256
import math
from pathlib import Path

ORDERS = ('IC','CI','CI','IC')


def library():
    path = Path(__file__).resolve().parents[1] / 'out/build/local/release/space_native_probe.dll'
    lib = ct.CDLL(str(path), winmode=0x100|0x800)  # DLL_LOAD_DIR and SYSTEM32 only
    lib.p37_open.argtypes = [ct.c_wchar_p]
    lib.p37_close.argtypes = []
    lib.p37_close.restype = None
    for method in (lib.p37_selftest,lib.p37_ui_selftest):
        method.argtypes = []; method.restype = ct.c_int
    lib.p37_sample.argtypes = [ct.c_int,ct.c_int,*([ct.c_wchar_p]*4),ct.c_int,
                               ct.POINTER(ct.c_double),ct.POINTER(ct.c_double),ct.POINTER(ct.c_longlong)]
    return lib, sha256(path.read_bytes()).hexdigest()


def measure(work, slots, d):
    lib, digest = library()
    def checked(rc, stage):
        if rc:
            d.emit('p37_failure',operation=stage,code=rc)
            raise ValueError('native probe failed')
    checked(lib.p37_selftest(), 'codec_selftest')
    ui_rc = lib.p37_ui_selftest()
    d.emit('p37_setup', binary_sha256=digest, codec_verified=True, isolated_preview_selftest=ui_rc)
    # Never fall back to the input desktop or certify P37 without a verified control paint.
    checked(ui_rc, 'private_desktop_selftest')
    def run(op,label,word='',ordinal=0):
        required=d.selected_slots(word,slots,True) if word else ()
        mode='count' if op==0 else 'page'
        oracle=d.sql('A',word,None,mode) if word else ''
        stmts={a:d.sql('I' if a=='I' else 'B',word,required,mode,preview='bounded',long_blocks=True) if word else '' for a in 'IC'}
        paths=','.join(map(str,required)); invariant=None
        for n,order in enumerate(('IC',*ORDERS)):
            samples={}
            for a in order:
                g=samples[a]=[]
                for _ in range(1 if n==0 else 3):
                    read,paint,units=ct.c_double(),ct.c_double(),ct.c_longlong()
                    checked(lib.p37_sample(int(a=='C'),op,stmts[a],oracle,word,paths,ordinal,ct.byref(read),ct.byref(paint),ct.byref(units)),label)
                    d.require(math.isfinite(read.value) and read.value>=0 and math.isfinite(paint.value) and paint.value>=0)
                    if invariant is None: invariant=units.value
                    d.require(invariant==units.value and (op!=0 or units.value=={'connect':185,'function':121,'return':193}[word]))
                    d.require((0<units.value<=50) if op==1 else (units.value>262144 if op>=2 else units.value>=0))
                    g.append([read.value,paint.value])
            if n: d.emit('p37_round',operation=label,case=word or ('small','middle','large')[ordinal],round=n,order=order,samples_ms=samples)
    try:
        checked(lib.p37_open(str(work)), 'open')
        for word in ('connect','function','return'):
            d.enter('native_'+word)
            run(0,'count',word); run(1,'first_page',word)
        for n in range(3):
            d.enter('native_body_'+str(n));run(2,'full',ordinal=n)
            if ui_rc==0: run(3,'full_preview',ordinal=n)
        d.emit('p37_verified',native_read=True,isolated_preview=(ui_rc==0))
    finally:
        lib.p37_close()
