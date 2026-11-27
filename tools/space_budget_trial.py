"""P36: fixed rare-posting cap. No disk candidates unless both terms pass."""
from hashlib import sha256

KINDS = ('B44','H')
FOLD = str.maketrans('ABCDEFGHIJKLMNOPQRSTUVWXYZ','abcdefghijklmnopqrstuvwxyz')


def rarity_oracle(raw, word):
    """Full presence + uncapped exact postings for query grams in <=8 windows only."""
    text = raw.decode('utf-16le','surrogatepass').partition('\0')[0].translate(FOLD)
    grams = {word[i:i+3] for i in range(len(word)-2)}
    ids = {g: [] for g in grams}
    for j, start in enumerate(range(0,len(text),256)):
        window = text[start:start+319]
        for g, windows in ids.items():
            if len(windows) <= 8 and g in window:
                windows.append(j)
    present = all(ids.values())
    rare = [set(w) for w in ids.values() if len(w)<=8]
    return bool(present), bool(present and (not rare or set.intersection(*rare)))


def eligible(avoided, payload):
    return payload <= 1024**2 and all(avoided[w]['B44'][0] > 0 for w in ('function', 'return'))


def run(dbs, slots, blocks, d, profile, codec, part, work, c_files):
    a,c = dbs['A'],dbs['C']
    req = {(k,w):codec[k]['prepare'](w,k,slots) for k in KINDS for w in part['WORDS']}
    d.enter('p36_encode')
    rows, digests = part['covered'](a,slots,codec,req,d,KINDS,'p36')
    lengths = [len(blobs['B44']) for blobs,_ in rows.values()]
    d.require(max(lengths)<=44*1024 and sum(lengths)<=1024**2)
    baseline, avoided = {}, {}
    for i,w in enumerate(part['WORDS']):
        d.enter('p36_diagnose_'+w)
        params = d.args(w); decoder=profile['inflate_text']
        stmts = part['configure'](c,slots,blocks,codec,req,d,decoder,w)
        for mode, stmt in stmts.items():
            oracle = a.execute(d.sql('A',w,None,mode),params).fetchall()
            d.require(c.execute(stmt,params).fetchall()==oracle)
            if mode=='count': count=oracle
        d.require(count==[((185,78,121,193,222)[i],)])
        skip = {key:[0,0] for key in (*KINDS,'presence','rare_unbudgeted')}
        def callback(raw,hit,band):
            blobs, native=digests[sha256(raw).digest()];d.require(hit==native[i])
            keeps={k:codec[k]['possible'](blobs[k],k,req[k,w]) for k in KINDS}
            keeps['presence'],keeps['rare_unbudgeted']=rarity_oracle(raw,w)
            d.require(keeps['presence']>=keeps['B44']>=keeps['rare_unbudgeted'])
            for k,keep in keeps.items():
                if not keep:
                    d.require(not hit);skip[k][0]+=1;skip[k][1]+=len(raw)
        bins=part['observed'](c,stmts['count'],params,count,w,decoder,d,callback)
        baseline[w]=part['totals'](bins);avoided[w]=skip
        expected=(*part['P33_TOTALS'],(19,1054822,26,1500852))[i]
        d.require(baseline[w]==expected and skip['H']==([3,2867984] if w=='function' else [0,0]))
        d.emit('p36_word',query=w,result_count=count[0][0],baseline=baseline[w],covered=part['totals'](bins[-2:]),avoided=skip)
    del digests
    passed=eligible(avoided,sum(lengths))
    d.emit('p36_gate',disk_eligible=passed,selected='B44' if passed else None,payload=sum(lengths),max_doc_bytes=max(lengths))
    if passed:
        part['disk'](dbs,slots,blocks,d,profile,codec,req,work,c_files,rows,{'C':None,'X':'B44','H':'H'},baseline,avoided)
