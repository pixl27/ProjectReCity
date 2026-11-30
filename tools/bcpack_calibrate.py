"""Calibrate external multi-subset BPTC predictors using an independently known BC block.

Each observation is a packed chunk, its uncompressed byte size, a zero-based
block index and the 16 standard BC bytes at that index. Reversing the endpoint
and index links independently recovers only the high bits this mode observed.
The resulting JSON can be passed to rpf9dump ttpf --history.
"""
import argparse
import json
from pathlib import Path
import sys

if __package__:
    from . import bcpack
    from . import bcpack_tables_bptc as bptc
else:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import bcpack
    import bcpack_tables_bptc as bptc


def _signature(codec, lanes, block, table):
    a, b = lanes[15][2 * block:2 * block + 2]
    if codec == 6:
        if a >= 10:
            raise ValueError(f"BC6H block {block} is not a two-subset mode")
        return a + 1, min(b, 31)
    rank = table["rank_of"][16 * a + b] if a < 32 and b < 16 else -1
    if rank < 0 or rank in table["inferred"]:
        raise ValueError(f"BC7 block {block} has unconfirmed signature rank {rank}")
    mode, partition, _, _ = table["config"][rank]
    if mode not in (0, 1, 2, 3, 7) or partition == 255:
        raise ValueError(f"BC7 block {block} is not a confirmed multi-subset mode")
    return mode, partition


def _fields(codec, mode, partition, block):
    """Read ordinary BC bitstream fields, including the implicit zero at each anchor."""
    bits = int.from_bytes(block, "little")
    if codec == 6:
        code = bcpack._BC6H_CODE[mode]
        if bits & (3 if code < 2 else 31) != code:
            raise ValueError("BC6H anchor mode disagrees with its signature")
        _, base, deltas, _ = bcpack._BC6H_INFO[code]
        widths = [w for d in deltas for w in (base, d, d, d)]
        fields = [0] * 12
        actual_partition = 0
        plan, pos = bcpack._bc6h_plan(code)
        for c, e, bit, source in plan:
            v = ((bits >> source) & 1) << bit
            if c < 0:
                actual_partition |= v
            else:
                fields[4 * c + e] |= v
        index_width = 3
        anchors = (0, bptc.BC7_ANCHOR2[partition])
    else:
        pos = mode + 1
        if bits & ((1 << pos) - 1) != 1 << mode:
            raise ValueError("BC7 anchor mode disagrees with its signature")
        pb = bcpack._B7_PB[mode]
        actual_partition = bits >> pos & ((1 << pb) - 1)
        pos += pb
        subsets = bcpack._B7_NS[mode]
        stored = (bcpack._B7_CB[mode],) * 3 + (bcpack._B7_AB[mode],)
        widths = [0] * 24
        fields = [0] * 24
        for c, width in enumerate(stored):
            for e in range(2 * subsets):
                k = 4 * e + c
                fields[k] = bits >> pos & ((1 << width) - 1)
                widths[k] = width
                pos += width
        pk = bcpack._B7_PK[mode]
        if pk:
            for sub in range(subsets):
                for e in range(2):
                    k = 8 * sub + 4 * e
                    fields[k] = 2 * fields[k] + ((bits >> pos) & 1)
                    widths[k] += 1
                    if pk == 1 or e == 1:
                        pos += 1
        index_width = bcpack._B7_IB[mode]
        anchors = ((0, bptc.BC7_ANCHOR2[partition]) if subsets == 2 else
                   (0, bptc.BC7_ANCHOR3A[partition], bptc.BC7_ANCHOR3B[partition]))
    if actual_partition != partition:
        raise ValueError("anchor partition disagrees with its signature")
    indices = []
    for pixel in range(16):
        n = index_width - (pixel in anchors)
        indices.append(bits >> pos & ((1 << n) - 1))
        pos += n
    if pos != 128:
        raise ValueError(f"unexpected standard block length {pos}")
    return fields, widths, indices, [index_width] * 16


def _deltas(codec, mode, lanes, block, endpoint):
    a = 2 * block
    if not endpoint:
        low, high = bcpack._DEINT
        out = []
        for y in range(4):
            for symbol in lanes[11 + y][a:a + 2]:
                pair = (high[symbol], low[symbol]) if y < 3 else (low[symbol], high[symbol])
                out.extend(bcpack._unzig(v) for v in pair)
        return out
    if codec == 6:
        out = []
        for c in range(3):
            out.extend((bcpack._inter(*lanes[2 + c][a:a + 2], 8),
                        bcpack._inter(*lanes[5 + c][a:a + 2], 5), *lanes[8 + c][a:a + 2]))
    else:
        out = [0] * 24
        for sub in range(bcpack._B7_NS[mode]):
            for c, lane in enumerate(bcpack._B7_LANE[sub]):
                if lane >= 0:
                    for e in range(2):
                        out[sub * 8 + e * 4 + c] = lanes[lane][a + e]
    return [bcpack._unzig(v) for v in out]


def _recover(codec, mode, lanes, table, block, values, widths, endpoint):
    while True:
        link_mode, _ = _signature(codec, lanes, block, table)
        if link_mode != mode:
            raise ValueError(f"predictor crosses modes at block {block}; precision conversion is ambiguous")
        a = 2 * block
        di = bcpack._inter8(*lanes[1][a:a + 2])
        distance = di
        if endpoint:
            distance = (di + bcpack._unzig(bcpack._inter8(*lanes[0][a:a + 2]))) & 255
        deltas = _deltas(codec, mode, lanes, block, endpoint)
        values = [(v - d) & ((1 << w) - 1) for v, w, d in zip(values, widths, deltas)]
        if not distance:
            if any(values):
                raise ValueError(f"anchor disagrees with zero predictor at block {block}")
            return None
        if distance > block:
            return 256 + block - distance, values
        block -= distance


def observe(raw, codec, size, block, known):
    """Return independent endpoint/index observations in left-aligned history precision."""
    if codec not in (6, 7) or len(known) != 16 or not 0 <= block < size // 16:
        raise ValueError("expected codec 6/7, one 16-byte standard block and an in-range block index")
    lanes, _ = bcpack.decode_lanes(raw, codec, size)
    table = bptc.load_bc7() if codec == 7 else None
    mode, partition = _signature(codec, lanes, block, table)
    fields, widths, indices, iw = _fields(codec, mode, partition, known)
    observations = []
    for endpoint, values, depths in ((True, fields, widths), (False, indices, iw)):
        recovered = _recover(codec, mode, lanes, table, block, values, depths, endpoint)
        if recovered is None:
            continue
        slot, values = recovered
        if codec == 7 and not endpoint:
            values += [0] * 16
            depths += [0] * 16
        max_bits = ((16, 10, 6, 6) * 3 if codec == 6 else (8,) * 24) if endpoint else (4,) * len(values)
        leading = [v << (m - d) for v, m, d in zip(values, max_bits, depths)]
        observations.append((codec, endpoint, slot, leading, depths, max_bits))
    return observations


def history_from(observations):
    merged = {}
    for codec, endpoint, slot, values, depths, max_bits in observations:
        key = codec, endpoint, slot
        prev, confirmed = merged.setdefault(key, ([0] * len(values), [0] * len(values)))
        for i, (v, depth, width) in enumerate(zip(values, depths, max_bits)):
            shift = width - min(depth, confirmed[i])
            if prev[i] >> shift != v >> shift:
                raise ValueError(f"conflicting observations at codec {codec}, slot {slot}, field {i}")
            if depth > confirmed[i]:
                prev[i], confirmed[i] = v, depth
    result = {}
    for (codec, endpoint, slot), (values, depths) in sorted(merged.items()):
        sec = result.setdefault("bc6h" if codec == 6 else "bc7", {})
        if codec == 6:
            prefix = "endpoint" if endpoint else "index"
            if endpoint:
                values = [values[i:i + 4] for i in (0, 4, 8)]
                depths = [depths[i:i + 4] for i in (0, 4, 8)]
            fields = {prefix + "History": values, prefix + "ConfirmedBits": depths}
        else:
            suffix = "Endpoint" if endpoint else "Index"
            fields = {"history" + ("Endpoints" if endpoint else "Indices"): values,
                      "history" + suffix + "Bits": depths, "history" + suffix + "ConfirmedBits": list(depths)}
        for field, value in fields.items():
            sec.setdefault(field, {})[str(slot)] = value
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sample", nargs=5, action="append", required=True,
                        metavar=("CODEC", "CHUNK", "SIZE", "INDEX", "BC_HEX"))
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    observations = []
    try:
        for codec, chunk, size, index, known in args.sample:
            observations.extend(observe(Path(chunk).read_bytes(), int(codec), int(size, 0),
                                        int(index, 0), bytes.fromhex(known)))
        if not observations:
            raise ValueError("none of the supplied anchors reaches external history")
        data = json.dumps(history_from(observations), indent=2) + "\n"
        args.out.write_text(data, encoding="utf-8")
    except (OSError, ValueError, bcpack.BcpackError) as exc:
        parser.exit(1, f"calibration failed: {exc}\n")


if __name__ == "__main__":
    main()
