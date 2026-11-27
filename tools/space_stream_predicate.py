"""P26 predicate probe; no database access or output.

The byte count is the number of UTF-16LE bytes actually inflated, including
any bytes after a match/NUL in the last output chunk. Streaming may return
without validating the remaining compressed stream. Use a separate full
integrity check when that matters. Trailing data after a zlib stream is ignored,
like zlib.decompress. Text must be well-formed UTF-16LE where decoded.
"""
import codecs
from functools import lru_cache
import re
import zlib

INPUT_CHUNK = 16 * 1024
OUTPUT_CHUNK = 16 * 1024
_INVALID = 'unsupported predicate arguments'


@lru_cache(maxsize=128)
def _pattern(needle):
    return re.compile(re.escape(needle), re.ASCII | re.IGNORECASE)


def match_blob(blob, needle, streaming=True):
    """Return (LIKE hit, inflated UTF-16LE byte count) for an ASCII literal.

    Only bytes blobs, 1..64 ASCII alphanumeric str needles, and bool streaming
    flags are supported. Invalid arguments raise ValueError with a fixed message.
    Malformed zlib or UTF-16LE data read by the probe raises an exception.
    """
    if (not isinstance(blob, bytes) or not isinstance(needle, str)
            or not 1 <= len(needle) <= 64
            or any(not ('a' <= c <= 'z' or 'A' <= c <= 'Z' or '0' <= c <= '9') for c in needle)
            or type(streaming) is not bool):
        raise ValueError(_INVALID)
    pattern = _pattern(needle)
    if not streaming:
        raw = zlib.decompress(blob)
        text = raw.decode('utf-16le')
        return bool(pattern.search(text.split('\0', 1)[0])), len(raw)

    inflater = zlib.decompressobj()
    decoder = codecs.getincrementaldecoder('utf-16le')('strict')
    offset = 0
    pending = b''
    tail = ''
    decoded_bytes = 0
    while True:
        if not pending and offset < len(blob):
            pending = blob[offset:offset + INPUT_CHUNK]
            offset += len(pending)
        before = len(pending)
        output = inflater.decompress(pending, OUTPUT_CHUNK)
        pending = inflater.unconsumed_tail
        decoded_bytes += len(output)
        text = decoder.decode(output, final=inflater.eof)
        nul = text.find('\0')
        visible = text if nul < 0 else text[:nul]
        combined = tail + visible
        if pattern.search(combined):
            return True, decoded_bytes
        if nul >= 0:
            return False, decoded_bytes
        if inflater.eof:
            return False, decoded_bytes
        tail = combined[-(len(needle) - 1):] if len(needle) > 1 else ''
        if not output and len(pending) == before:
            raise ValueError('truncated or stalled zlib stream')
