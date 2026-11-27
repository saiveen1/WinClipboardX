"""P31 isolated document-bitmap probe. Not an additive full-query stage."""
import time


def run(db_i, db_b, required, word, all_bits, emit):
    # A real IN list is built and consumed; omits FTS, long-block checks, paths,
    # LIKE and decompression. Includes the primary-key probes on history_items.
    if not required or word not in ('connect', 'connection'):
        raise ValueError('unexpected screen arguments')
    sql = ('SELECT count(*) FROM history_items WHERE id IN '
           '(SELECT doc FROM trial_bitmap WHERE ' + all_bits(required) + ')')
    arms = {'I': db_i, 'B': db_b}
    expected = db_i.execute(sql).fetchone()
    if expected[0] <= 0 or db_b.execute(sql).fetchone() != expected:
        raise ValueError('screen count mismatch')
    for order in ('IB', 'BI', 'BI', 'IB'):
        samples = {}
        for arm in order:
            samples[arm] = []
            for _ in range(2):
                start = time.perf_counter_ns()
                got = arms[arm].execute(sql).fetchone()
                elapsed = (time.perf_counter_ns() - start) / 1e6
                if got != expected:
                    raise ValueError('unstable screen count')
                samples[arm].append(elapsed)
        emit('doc_screen_cost', query=word, order=order, candidates=expected[0], samples=samples)
