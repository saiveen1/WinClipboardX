"""Check true-match witnesses on every P32-covered raw history body, independent of FTS routing."""
WORDS = ('connect', 'connection', 'function', 'return')
FOLD = str.maketrans('ABCDEFGHIJKLMNOPQRSTUVWXYZ', 'abcdefghijklmnopqrstuvwxyz')


def run(a, slots, gram_module, emit):
    if a.execute('PRAGMA encoding').fetchone()[0].lower() != 'utf-16le':
        raise ValueError('audit requires UTF-16LE')
    likes = ','.join('text_content LIKE ?' for _ in WORDS)
    stmt = (f'SELECT CAST(text_content AS BLOB),{likes} FROM history_items '
            "WHERE item_kind='text' AND typeof(text_content)='text' "
            'AND length(CAST(text_content AS BLOB)) > 262144')
    docs = 0
    hits = dict.fromkeys(WORDS, 0)
    for raw, *native in a.execute(stmt, tuple('%' + w + '%' for w in WORDS)):
        docs += 1
        visible = raw.decode('utf-16le', 'surrogatepass').partition('\0')[0].translate(FOLD)
        for word, hit in zip(WORDS, native):
            at = visible.find(word)
            if bool(hit) != (at >= 0):
                raise ValueError('native/folded truth mismatch')
            if hit:
                start = at // 256 * 256
                window = visible[start:start+256+63]
                if not gram_module['witness_possible'](window, word, slots):
                    raise ValueError('native true witness excluded')
                hits[word] += 1
    emit('covered_positive_audit', docs=docs, verified_hits=hits)
