"""P37–40 native integration using generated data only. No active/reference store is opened."""
from pathlib import Path
from types import SimpleNamespace
from contextlib import closing
import ctypes as ct
import os
import runpy
import sqlite3
import tempfile
import unittest
import uuid
import zlib

TOOLS=Path(__file__).resolve().parents[2]/'tools'
d=SimpleNamespace(**runpy.run_path(str(TOOLS/'space_index_disk_trial.py')))
lib, _=runpy.run_path(str(TOOLS/'space_native_trial.py'))['library']()
dp=ct.POINTER(ct.c_double); kp=ct.POINTER(ct.c_longlong)
lib.p38_open.argtypes=[ct.c_wchar_p]; lib.p38_selftest.argtypes=[]
lib.p38_body.argtypes=[ct.c_int,ct.c_int,ct.c_int,dp,kp]
lib.p39_query.argtypes=[ct.c_int,ct.c_int,*([ct.c_wchar_p]*4),dp,kp]
lib.p40_open.argtypes=lib.p38_open.argtypes
lib.p40_body.argtypes=lib.p38_body.argtypes
lib.p40_query.argtypes=lib.p39_query.argtypes


def zstd_frame(raw):
    """Build a checksummed single frame with the same toolchain runtime, never via PATH."""
    z=ct.CDLL(str(Path(lib._name).with_name('libzstd.dll')),winmode=0x100|0x800)
    ptr,size=ct.c_void_p,ct.c_size_t
    for name,result,args in [('createCCtx',ptr,[]),('freeCCtx',size,[ptr]),('compressBound',size,[size]),
            ('CCtx_setParameter',size,[ptr,ct.c_int,ct.c_int]),('isError',ct.c_uint,[size]),
            ('compress2',size,[ptr,ptr,size,ptr,size])]:
        f=getattr(z,'ZSTD_'+name); f.argtypes=args; f.restype=result
    ctx=z.ZSTD_createCCtx()
    if not ctx: raise RuntimeError('zstd context')
    try:
        if z.ZSTD_isError(z.ZSTD_CCtx_setParameter(ctx,201,1)): raise RuntimeError('zstd checksum')
        buf=ct.create_string_buffer(z.ZSTD_compressBound(len(raw)))
        n=z.ZSTD_compress2(ctx,buf,len(buf),raw,len(raw))
        if z.ZSTD_isError(n): raise RuntimeError('zstd compression')
        return buf.raw[:n]
    finally: z.ZSTD_freeCCtx(ctx)


def p40_sql(arm,word,op):
    mode=('count','page')[op]
    stmt=d.sql('B' if arm else 'I',word,(0,),mode,long_blocks=True,preview='bounded')
    if arm in (2,3):
        frame=("CASE WHEN length(text_z)=0 THEN (SELECT frame FROM p40_bodies WHERE doc=history_items.id) ELSE text_z END"
               if arm==2 else "CASE WHEN typeof(text_z)='integer' THEN text_content ELSE text_z END")
        for udf in ('inflate_text','prefix_text'):
            stmt=stmt.replace(f'{udf}(text_z)',f'{udf}({frame})')
    return stmt,d.sql('A',word,None,mode)


class NativeFixture(unittest.TestCase):
    def test_codec_and_isolated_control(self):
        self.assertEqual(lib.p37_selftest(),0)
        self.assertEqual(lib.p38_selftest(),0)
        self.assertEqual(lib.p37_ui_selftest(),0)

    def test_actual_abi_on_owned_generated_files(self):
        root=Path(os.environ['PI_SCRATCH_DIR']).resolve()
        with tempfile.TemporaryDirectory(dir=root) as tmp:
            from unittest.mock import patch
            work=Path(tmp)/('reference-measure-'+str(uuid.uuid4()));work.mkdir()
            with patch.dict(os.environ,{'PI_SCRATCH_DIR':tmp,**dict.fromkeys(('TEMP','TMP','SQLITE_TMPDIR'),str(work))}):
                samples=['x'*131073+'connect','🙂'*100000+'\0connect','y'*500000+'CONNECT']
                for arm in 'AICMZ':
                    with closing(sqlite3.connect(work/(arm+'.db'))) as db:
                        db.executescript("PRAGMA encoding='UTF-16le'; CREATE TABLE history_items(id INTEGER PRIMARY KEY,item_kind TEXT,text_content TEXT,image_rel_path TEXT,thumb_rel_path TEXT,source_app TEXT,dedup_key TEXT,search_terms TEXT,is_pinned INTEGER,paste_count INTEGER,order_rank INTEGER,created_at INTEGER,updated_at INTEGER,imported_legacy_id INTEGER,imported_legacy_uuid TEXT,text_z BLOB); CREATE VIRTUAL TABLE history_fts USING fts5(term); CREATE TABLE trial_bitmap(doc INTEGER PRIMARY KEY,bits BLOB); CREATE TABLE trial_long_blocks(doc INTEGER PRIMARY KEY,masks BLOB);")
                        if arm=='M': db.execute('ALTER TABLE history_items ADD COLUMN text_raw_bytes INTEGER')
                        boundary='function'+'x'*(131072-len('function'))
                        for n,body in enumerate([*samples,boundary],1):
                            raw=body.encode('utf-16le'); original=arm in 'AI'
                            packed=None if original else zstd_frame(raw) if arm=='Z' else zlib.compress(raw)
                            db.execute("INSERT INTO history_items(id,item_kind,text_content,text_z) VALUES(?,'text',?,?)",(n,body if original else None,packed))
                            if arm=='M': db.execute('UPDATE history_items SET text_raw_bytes=? WHERE id=?',(len(raw),n))
                            db.execute('INSERT INTO trial_bitmap VALUES(?,?)',(n,b'\1'+bytes(63)))
                        # Non-target BLOB/NULL and ordinary raw text with no marker. Force both unusual
                        # previews into the page even with SQLite builds that disable LIKE for BLOBs.
                        for n,content,path in ((5,b'\x80\0','return'),(6,None,'return'),(7,'return',None)):
                            db.execute("INSERT INTO history_items(id,item_kind,text_content,image_rel_path) VALUES(?,'text',?,?)",(n,content,path))
                        db.commit()
                self.assertNotEqual(lib.p37_open(str(work.parent)),0);self.assertEqual(lib.p37_open(str(work)),0)
                try:
                    def sample(arm,op,stmt,oracle,w,slots,n):
                        t,p=ct.c_double(),ct.c_double();u=ct.c_longlong()
                        rc=lib.p37_sample(arm,op,stmt,oracle,w,slots,n,ct.byref(t),ct.byref(p),ct.byref(u))
                        return rc,t.value,p.value,u.value
                    for arm in range(2):
                        for op,mode in enumerate(('count','page')):
                            query=d.sql('B' if arm else 'I','connect',(0,),mode,long_blocks=True,preview='bounded')
                            rc,t,p,u=sample(arm,op,query,d.sql('A','connect',None,mode),'connect','0',0)
                            self.assertEqual((rc,p,u),(0,0,2));self.assertGreaterEqual(t,0)
                        for n,text in enumerate(samples):
                            rc,t,p,u=sample(arm,2,'','','','',n)
                            self.assertEqual((rc,p,u),(0,0,len(text.encode('utf-16le'))))
                        rc,t,p,u=sample(arm,3,'','','','',1)
                        self.assertEqual((rc,u),(0,len(samples[1].encode('utf-16le'))));self.assertGreater(p,0)
                        self.assertNotEqual(sample(arm,0,'SELECT 1','SELECT 1','connect','0',0)[0],0)
                finally: lib.p37_close()
                self.assertNotEqual(lib.p38_open(str(work.parent)),0)
                self.assertEqual(lib.p38_open(str(work)),0)
                try:
                    u=ct.c_longlong(); m=(ct.c_double*6)(); elapsed=ct.c_double()
                    for arm in range(5):
                        for n,body in enumerate(samples):
                            for profile in (0,1):
                                self.assertEqual(lib.p38_body(arm,n,profile,m,ct.byref(u)),0)
                                self.assertEqual(u.value,len(body.encode('utf-16le')))
                                self.assertGreater(m[0],0)
                                if not profile: self.assertEqual(list(m)[1:],[0]*5)
                                else:
                                    self.assertAlmostEqual(m[0],sum(m[1:5])); self.assertGreaterEqual(m[5],1)
                                    self.assertTrue(all(x>=0 for x in m))
                    for arm in (0,1,3):
                        for op,mode in enumerate(('count','page')):
                            query=d.sql('B' if arm else 'I','connect',(0,),mode,long_blocks=True,preview='bounded')
                            rc=lib.p39_query(arm,op,query,d.sql('A','connect',None,mode),'connect','0',ct.byref(elapsed),ct.byref(u))
                            self.assertEqual((rc,u.value),(0,2)); self.assertGreaterEqual(elapsed.value,0)
                    self.assertNotEqual(lib.p39_query(3,1,'SELECT 1','SELECT 1','connect','0',ct.byref(elapsed),ct.byref(u)),0)
                finally: lib.p37_close()
                # No M file may be needed or opened by P40, even for its I/Z controls.
                (work/'M.db').rename(work/'M.disabled')
                self.exercise_p40(work,samples)
                (work/'M.disabled').rename(work/'M.db')
                # After all immutable handles are released, damage only this owned fixture.
                with closing(sqlite3.connect(work/'M.db')) as db:
                    db.execute('UPDATE history_items SET text_raw_bytes=text_raw_bytes-2 WHERE id=1'); db.commit()
                with closing(sqlite3.connect(work/'Z.db')) as db:
                    frame=bytearray(db.execute('SELECT text_z FROM history_items WHERE id=1').fetchone()[0]); frame[-1]^=1
                    db.execute('UPDATE history_items SET text_z=? WHERE id=1',(frame,)); db.commit()
                self.assertEqual(lib.p38_open(str(work)),0)
                try:
                    for arm in (2,3):
                        self.assertNotEqual(lib.p38_body(arm,0,0,m,ct.byref(u)),0)
                        self.assertEqual((list(m),u.value),([0]*6,0))
                finally: lib.p37_close()

    def exercise_p40(self,work,samples):
        # All inputs are generated above. Move the exact stored bytes, without re-encoding.
        for arm in ('S','E'):
            with closing(sqlite3.connect(work/'Z.db')) as src, closing(sqlite3.connect(work/(arm+'.db'))) as db:
                src.backup(db)
                if arm=='S':
                    db.execute('PRAGMA foreign_keys=ON')
                    db.execute('CREATE TABLE p40_bodies(doc INTEGER PRIMARY KEY REFERENCES history_items(id) ON DELETE CASCADE,frame BLOB NOT NULL)')
                    db.execute('INSERT INTO p40_bodies SELECT id,text_z FROM history_items WHERE id IN (1,2,3)')
                    db.execute("UPDATE history_items SET text_z=x'' WHERE id IN (1,2,3)")
                else:
                    db.execute('UPDATE history_items SET text_content=text_z,text_z=1 WHERE id IN (1,2,3)')
                db.commit()
        m=(ct.c_double*6)(); u=ct.c_longlong(); elapsed=ct.c_double()
        def query(arm,op,word,shape=None):
            stmt,oracle=p40_sql(arm if shape is None else shape,word,op)
            return lib.p40_query(arm,op,stmt,oracle,word,'0',ct.byref(elapsed),ct.byref(u))
        self.assertNotEqual(lib.p40_open(str(work.parent)),0)
        self.assertEqual(lib.p40_open(str(work)),0)
        try:
            for arm in range(4):
                for ordinal,body in enumerate(samples):
                    for profile in (0,1):
                        self.assertEqual(lib.p40_body(arm,ordinal,profile,m,ct.byref(u)),0)
                        self.assertEqual(u.value,len(body.encode('utf-16le')))
                        self.assertGreater(m[0],0)
                        if profile:
                            self.assertAlmostEqual(m[0],sum(m[1:5])); self.assertGreaterEqual(m[5],1)
                            self.assertTrue(all(x>=0 for x in m))
                        else: self.assertEqual(list(m)[1:],[0]*5)
                for op in (0,1):
                    for word,n in [('connect',2),('function',1),('return',3)]:
                        self.assertEqual(query(arm,op,word),0)
                        self.assertEqual(u.value,n); self.assertGreaterEqual(elapsed.value,0)
                    self.assertNotEqual(query(arm,op,'connect',(arm+1)%4),0)
            for word,n in [('connect',2),('function',1),('return',3)]:
                stmt, oracle=p40_sql(2,word,0)
                frame='CASE WHEN length(text_z)=0 THEN (SELECT frame FROM p40_bodies WHERE doc=history_items.id) ELSE text_z END'
                old=f"COALESCE(CASE WHEN text_z IS NULL THEN text_content ELSE inflate_text({frame}) END,'') LIKE ?"
                self.assertEqual(stmt.count(old),1)
                stmt=stmt.replace(old,f"CASE WHEN text_z IS NULL THEN COALESCE(text_content,'') LIKE ? ELSE z_contains({frame}) END")
                self.assertEqual(lib.p40_query(4,0,stmt,oracle,word,'0',ct.byref(elapsed),ct.byref(u)),0)
                self.assertEqual(u.value,n)
            self.assertNotEqual(query(0,0,'other'),0)
        finally: lib.p37_close()
        with closing(sqlite3.connect(work/'S.db')) as db:
            db.execute('DELETE FROM p40_bodies WHERE doc=1'); db.commit()
        with closing(sqlite3.connect(work/'E.db')) as db:
            # Valid checksum and correct decoded length, but wrong contents: must fail oracle equality.
            wrong=zstd_frame(('x'*len(samples[0])).encode('utf-16le'))
            db.execute('UPDATE history_items SET text_content=? WHERE id=1',(wrong,)); db.commit()
        self.assertEqual(lib.p40_open(str(work)),0)
        try:
            for arm in (2,3):
                self.assertNotEqual(lib.p40_body(arm,0,1,m,ct.byref(u)),0)
                self.assertEqual((list(m),u.value),([0]*6,0))
                for op in (0,1):
                    self.assertNotEqual(query(arm,op,'connect'),0)
                    self.assertEqual((elapsed.value,u.value),(0,0))
        finally: lib.p37_close()

if __name__=='__main__': unittest.main()
