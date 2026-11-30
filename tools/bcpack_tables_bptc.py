"""Public BPTC (BC6H and BC7) specification tables and runtime history loader.

Everything embedded in this module is either standard public D3D11 / Khronos
BPTC specification data (2-subset and 3-subset partition masks and anchor pixel
indices) or the BC7 lane-15 bitstream signature permutation (`BC7_CONFIG`).

BCPack's 256-entry initial endpoint/index history buffers for BC6H and BC7 are
**not** embedded in this repository because they are unpublished codec
constants that can only be recovered locally from the player's own texture
pools. Callers can decode self-contained BC6H/BC7 chunks (delta chains that
stay within the chunk) with `history=None`, or pass a locally generated JSON
file or directory (`--history <path>`) at runtime.
"""
import json
import os

# Standard D3D11 / Khronos BPTC 2-subset (64 x 16 pixels, 1 bit/pixel) and
# 3-subset (64 x 16 pixels, 2 bits/pixel) partition masks.
_BC7_PART2_PACKED = (
    0xcccc, 0x8888, 0xeeee, 0xecc8, 0xc880, 0xfeec, 0xfec8, 0xec80,
    0xc800, 0xffec, 0xfe80, 0xe800, 0xffe8, 0xff00, 0xfff0, 0xf000,
    0xf710, 0x008e, 0x7100, 0x08ce, 0x008c, 0x7310, 0x3100, 0x8cce,
    0x088c, 0x3110, 0x6666, 0x366c, 0x17e8, 0x0ff0, 0x718e, 0x399c,
    0xaaaa, 0xf0f0, 0x5a5a, 0x33cc, 0x3c3c, 0x55aa, 0x9696, 0xa55a,
    0x73ce, 0x13c8, 0x324c, 0x3bdc, 0x6996, 0xc33c, 0x9966, 0x0660,
    0x0272, 0x04e4, 0x4e40, 0x2720, 0xc936, 0x936c, 0x39c6, 0x639c,
    0x9336, 0x9cc6, 0x817e, 0xe718, 0xccf0, 0x0fcc, 0x7744, 0xee22,
)

_BC7_PART3_PACKED = (
    0xaa685050, 0x6a5a5040, 0x5a5a4200, 0x5450a0a8, 0xa5a50000, 0xa0a05050,
    0x5555a0a0, 0x5a5a5050, 0xaa550000, 0xaa555500, 0xaaaa5500, 0x90909090,
    0x94949494, 0xa4a4a4a4, 0xa9a59450, 0x2a0a4250, 0xa5945040, 0x0a425054,
    0xa5a5a500, 0x55a0a0a0, 0xa8a85454, 0x6a6a4040, 0xa4a45000, 0x1a1a0500,
    0x0050a4a4, 0xaaa59090, 0x14696914, 0x69691400, 0xa08585a0, 0xaa821414,
    0x50a4a450, 0x6a5a0200, 0xa9a58000, 0x5090a0a8, 0xa8a09050, 0x24242424,
    0x00aa5500, 0x24924924, 0x24499224, 0x50a50a50, 0x500aa550, 0xaaaa4444,
    0x66660000, 0xa5a0a5a0, 0x50a050a0, 0x69286928, 0x44aaaa44, 0x66666600,
    0xaa444444, 0x54a854a8, 0x95809580, 0x96969600, 0xa85454a8, 0x80959580,
    0xaa141414, 0x96960000, 0xaaaa1414, 0xa05050a0, 0xa0a5a5a0, 0x96000000,
    0x40804080, 0xa9a8a9a8, 0xaaaaaa44, 0x2a4a5254,
)

# Second and third subset anchor pixel indices (subset 0 anchor is always 0).
# BC6H two-region partitions use the first 32 entries of BC7_ANCHOR2.
BC7_ANCHOR2 = (
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
    15, 2, 8, 2, 2, 8, 8, 15, 2, 8, 2, 2, 8, 8, 2, 2,
    15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6,
    6, 2, 6, 8, 15, 15, 2, 2, 15, 15, 15, 15, 15, 2, 2, 15,
)

BC7_ANCHOR3A = (
    3, 3, 15, 15, 8, 3, 15, 15, 8, 8, 6, 6, 6, 5, 3, 3,
    3, 3, 8, 15, 3, 3, 6, 10, 5, 8, 8, 6, 8, 5, 15, 15,
    8, 15, 3, 5, 6, 10, 8, 15, 15, 3, 15, 5, 15, 15, 15, 15,
    3, 15, 5, 5, 5, 8, 5, 10, 5, 10, 8, 13, 15, 12, 3, 3,
)

BC7_ANCHOR3B = (
    15, 8, 8, 3, 15, 15, 3, 8, 15, 15, 15, 15, 15, 15, 15, 8,
    15, 8, 15, 3, 15, 8, 15, 8, 3, 15, 6, 10, 15, 15, 10, 8,
    15, 3, 15, 10, 10, 8, 9, 10, 6, 15, 8, 15, 3, 6, 6, 8,
    15, 3, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3, 15, 15, 8,
)

# BC7 lane-15 signature rank -> (mode, partition, rotation, index_selection).
# Lane-15 symbol pairs (a, b) on the 32 x 16 grid are ranked by
# `((a + 1) * (b + 1), a)` ascending. Modes 7, 6, 5, 4, 3 and 1 follow exact
# descending formulas; the 22 mode-2 partitions placed before mode 1 and the
# remaining 42 placed after mode 0 are both descending subsets of 0..63.
_BC7_MODE2_HEAD = (
    63, 59, 58, 57, 54, 53, 52, 47, 43, 42, 40,
    38, 37, 35, 34, 32, 23, 21, 18, 17, 16, 11,
)


def _build_bc7_config():
    head_set = set(_BC7_MODE2_HEAD)
    mode2_tail = tuple(p for p in range(63, -1, -1) if p not in head_set)
    return (
        tuple((7, 63 - r, 0, 0) for r in range(64))
        + ((6, 0, 0, 0),)
        + tuple((5, 0, 3 - r, 0) for r in range(4))
        + tuple((4, 0, (7 - r) >> 1, (7 - r) & 1) for r in range(8))
        + tuple((3, 63 - r, 0, 0) for r in range(64))
        + tuple((2, p, 0, 0) for p in _BC7_MODE2_HEAD)
        + tuple((1, 63 - r, 0, 0) for r in range(64))
        + tuple((0, p, 0, 0) for p in (*range(15, 7, -1), *range(5, -1, -1)))
        + tuple((2, p, 0, 0) for p in mode2_tail)
        + ((0, 7, 0, 0), (0, 6, 0, 0), (255, 255, 0, 0))
    )


BC7_CONFIG = _build_bc7_config()

# Signature ranks whose mode-2 partition assignment is inferred from anchor
# positions and order only; strict mode refuses chunks that reference them.
BC7_CONFIG_INFERRED = frozenset((149, 151, 152, 153, 246, 248, 251, 252, 253, 254))

_EMPTY_BC6H_EH = tuple(((0, 0, 0, 0), (0, 0, 0, 0), (0, 0, 0, 0)) for _ in range(256))
_EMPTY_BC6H_IH = tuple((0,) * 16 for _ in range(256))
_EMPTY_BC6H_CLS = (0,) * 256

_EMPTY_BC7_EP = tuple((0,) * 24 for _ in range(256))
_EMPTY_BC7_IX = tuple((0,) * 32 for _ in range(256))

_BC7_STATIC_CACHE = None
_FILE_CACHE = {}


def _bc7_static():
    """Return unpacked public D3D11/Khronos BC7 partition/anchor/signature tables."""
    global _BC7_STATIC_CACHE
    if _BC7_STATIC_CACHE is None:
        part2 = tuple(
            tuple((mask >> p) & 1 for p in range(16)) for mask in _BC7_PART2_PACKED
        )
        part3 = tuple(
            tuple((mask >> (2 * p)) & 3 for p in range(16)) for mask in _BC7_PART3_PACKED
        )
        cells = sorted(
            ((a, b) for a in range(32) for b in range(16)),
            key=lambda ab: ((ab[0] + 1) * (ab[1] + 1), ab[0]),
        )
        rank_of = [-1] * 512
        for rank, (a, b) in enumerate(cells):
            if rank < len(BC7_CONFIG):
                rank_of[a * 16 + b] = rank
        _BC7_STATIC_CACHE = {
            "partition2": part2,
            "partition3": part3,
            "anchor2": BC7_ANCHOR2,
            "anchor3a": BC7_ANCHOR3A,
            "anchor3b": BC7_ANCHOR3B,
            "config": BC7_CONFIG,
            "inferred": BC7_CONFIG_INFERRED,
            "rank_of": tuple(rank_of),
        }
    return _BC7_STATIC_CACHE


def _read_history_section(history, codec_key, *marker_keys):
    """Resolve `history` (None, dict, JSON file, or directory) for one codec."""
    if history is None:
        return None
    if isinstance(history, dict):
        data = history
    else:
        path = os.fspath(history)
        if os.path.isdir(path):
            candidate = os.path.join(path, f"{codec_key}.json")
            if not os.path.isfile(candidate):
                return None
            path = candidate
        abspath = os.path.abspath(path)
        mtime = os.path.getmtime(abspath)
        cached = _FILE_CACHE.get(abspath)
        if cached is not None and cached[0] == mtime:
            data = cached[1]
        else:
            with open(abspath, "r", encoding="utf-8") as fh:
                data = json.load(fh)
            if not isinstance(data, dict):
                raise ValueError(f"{path}: expected a JSON object")
            _FILE_CACHE[abspath] = (mtime, data)
    if codec_key in data:
        section = data[codec_key]
        if not isinstance(section, dict):
            raise ValueError(f"{codec_key}: expected a JSON object")
        return section
    return data if any(key in data for key in marker_keys) else None


def _iter_entries(obj, count=256, *, include_null=False):
    """Yield `(index, value)` pairs from a 256-list or sparse `{index: value}` dict."""
    if obj is None:
        return
    if isinstance(obj, list):
        if len(obj) != count:
            raise ValueError(f"expected {count} entries, got {len(obj)}")
        for i, v in enumerate(obj):
            if v is not None or include_null:
                yield i, v
    elif isinstance(obj, dict):
        for k, v in obj.items():
            i = int(k)
            if not 0 <= i < count:
                raise ValueError(f"history entry index {i} outside 0..{count - 1}")
            if v is not None or include_null:
                yield i, v
    else:
        raise ValueError("history table must be a 256-element list or index-keyed dict")


def _is_integer_row(val, length):
    return isinstance(val, (list, tuple)) and len(val) == length and all(type(v) is int for v in val)


def _is_bc6h_endpoint(channels, limits):
    return isinstance(channels, (list, tuple)) and len(channels) == 3 and all(
        _is_integer_row(ch, 4) and all(0 <= v <= limit for v, limit in zip(ch, limits))
        for ch in channels
    )


def _flatten_bc7_entry(val, expected_len):
    """Flatten nested `[3][2][4]` / `[2][16]` or flat `24`/`32` BC7 entry to a tuple of ints."""
    out = []

    def _walk(x):
        if isinstance(x, (list, tuple)):
            for item in x:
                _walk(item)
        else:
            out.append(x)

    _walk(val)
    if _is_integer_row(out, expected_len):
        return tuple(out)


def _load_bc7_history(sec, value_key, depth_key, confirmed_key, empty, max_depth):
    values = list(empty)
    bits = list(empty)
    confirmed = list(empty)
    supplied = set()
    width = len(empty[0])
    max_value = (1 << max_depth) - 1
    for i, value in _iter_entries(sec.get(value_key)):
        row = _flatten_bc7_entry(value, width)
        if row is not None and all(0 <= v <= max_value for v in row):
            values[i] = row
            supplied.add(i)
    # Depths describe supplied values. Invalid depths leave the component unknown.
    for key, depths in ((depth_key, bits), (confirmed_key, confirmed)):
        for i, value in _iter_entries(sec.get(key)):
            if i in supplied:
                row = _flatten_bc7_entry(value, width)
                if row is not None:
                    depths[i] = tuple(d if 0 <= d <= max_depth else 0 for d in row)
    return values, bits, confirmed


def load_bc6h(history=None, *, include_endpoint_bits=False, include_index_bits=False):
    """Return `(endpoint_history, index_history, endpoint_class, index_class)`.

    With `history=None`, returns empty/unknown tables (class `0` for all 256
    entries) so self-contained BC6H chunks still decode strictly without any
    external file. When `history` is a local JSON file, directory containing
    `bc6h.json`, or dict, populates the BC6H initial history tables from it.
    With `include_endpoint_bits=True`, append a dict of explicitly confirmed
    leading-bit counts by endpoint slot. With `include_index_bits=True`,
    append the corresponding per-pixel index precision after any endpoint depths.
    """
    sec = _read_history_section(history, "bc6h", "endpointHistory", "indexHistory")
    if sec is None:
        result = _EMPTY_BC6H_EH, _EMPTY_BC6H_IH, _EMPTY_BC6H_CLS, _EMPTY_BC6H_CLS
        if include_endpoint_bits:
            result += ({},)
        if include_index_bits:
            result += ({},)
        return result
    eh = list(_EMPTY_BC6H_EH)
    ih = list(_EMPTY_BC6H_IH)
    ec = list(_EMPTY_BC6H_CLS)
    ic = list(_EMPTY_BC6H_CLS)
    endpoints = set()
    indices = set()
    # BC6H stores left-aligned endpoint predictors with widths 16, 10, 6 and 6.
    widths = (16, 10, 6, 6)
    endpoint_max = tuple((1 << width) - 1 for width in widths)
    for i, channels in _iter_entries(sec.get("endpointHistory")):
        if _is_bc6h_endpoint(channels, endpoint_max):
            eh[i] = tuple(tuple(ch) for ch in channels)
            endpoints.add(i)
    for i, pixels in _iter_entries(sec.get("indexHistory")):
        if _is_integer_row(pixels, 16) and all(0 <= v <= 0xF for v in pixels):
            ih[i] = tuple(pixels)
            indices.add(i)
    # A class without a matching value cannot make an empty slot known.
    for i, cls in _iter_entries(sec.get("endpointClass")):
        if i in endpoints and type(cls) is int and 0 <= cls <= 3:
            ec[i] = cls
    for i, cls in _iter_entries(sec.get("indexClass")):
        if i in indices and type(cls) is int and 0 <= cls <= 3:
            ic[i] = cls
    endpoint_bits = {}
    for i, depth in _iter_entries(sec.get("endpointConfirmedBits"), include_null=True):
        if i in endpoints:
            if _is_bc6h_endpoint(depth, widths):
                row = tuple(tuple(ch) for ch in depth)
                endpoint_bits[i] = row
                if ec[i] == 3 and row != (widths,) * 3:
                    ec[i] = int(any(any(ch) for ch in row))
            else:
                ec[i] = 0
    index_bits = {}
    for i, depth in _iter_entries(sec.get("indexConfirmedBits"), include_null=True):
        if i in indices:
            if _is_integer_row(depth, 16) and all(0 <= d <= 4 for d in depth):
                row = tuple(depth)
                index_bits[i] = row
                if ic[i] == 3 and min(row) < 4:
                    ic[i] = int(any(row))
            else:
                ic[i] = 0
    result = tuple(eh), tuple(ih), tuple(ec), tuple(ic)
    if include_endpoint_bits:
        result += (endpoint_bits,)
    if include_index_bits:
        result += (index_bits,)
    return result


def load_bc7(history=None):
    """Return the BC7 partition, anchor, signature, and history tables.

    With `history=None`, built-in history slots have depth `0` (unknown) so
    self-contained BC7 chunks decode strictly without external data while any
    reference to built-in history cleanly refuses. When `history` is a local
    JSON file, directory containing `bc7.json`, or dict, loads the BC7 initial
    history tables from it.
    """
    static = _bc7_static()
    sec = _read_history_section(history, "bc7", "historyEndpoints", "historyIndices")
    if sec is None:
        return {
            **static,
            "history_endpoints": _EMPTY_BC7_EP,
            "history_endpoint_bits": _EMPTY_BC7_EP,
            "history_endpoint_confirmed_bits": _EMPTY_BC7_EP,
            "history_indices": _EMPTY_BC7_IX,
            "history_index_bits": _EMPTY_BC7_IX,
            "history_index_confirmed_bits": _EMPTY_BC7_IX,
            "last_resort": frozenset(),
        }
    ep, ep_b, ep_cb = _load_bc7_history(
        sec, "historyEndpoints", "historyEndpointBits", "historyEndpointConfirmedBits", _EMPTY_BC7_EP, 8
    )
    ix, ix_b, ix_cb = _load_bc7_history(
        sec, "historyIndices", "historyIndexBits", "historyIndexConfirmedBits", _EMPTY_BC7_IX, 4
    )
    # Mid-range fill for endpoints known to 0 < d < 8 leading bits.
    # Readers taking <= d bits shift the low bits away unchanged.
    for i in range(256):
        depth = ep_b[i]
        if any(0 < d < 8 for d in depth):
            row = ep[i]
            ep[i] = tuple(
                ((v >> (8 - d) << (8 - d)) | (1 << (7 - d))) if 0 < d < 8 else v
                for v, d in zip(row, depth)
            )
    last_resort = set()
    markers = sec.get("historyEndpointLastResort")
    if markers is None:
        markers = ()
    if not isinstance(markers, (list, tuple)):
        raise ValueError("historyEndpointLastResort must be an array of entries")
    for item in markers:
        if _is_integer_row(item, 4):
            k, sub, e, c = item
            last_resort.add((k, sub * 8 + e * 4 + c))
        elif _is_integer_row(item, 2):
            last_resort.add(tuple(item))
        else:
            raise ValueError("historyEndpointLastResort entries must have 2 or 4 integers")
    return {
        **static,
        "history_endpoints": tuple(ep),
        "history_endpoint_bits": tuple(ep_b),
        "history_endpoint_confirmed_bits": tuple(ep_cb),
        "history_indices": tuple(ix),
        "history_index_bits": tuple(ix_b),
        "history_index_confirmed_bits": tuple(ix_cb),
        "last_resort": frozenset(last_resort),
    }
