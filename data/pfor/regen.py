# Licensed to the Apache Software Foundation (ASF) under one
# or more contributor license agreements.  See the NOTICE file
# distributed with this work for additional information
# regarding copyright ownership.  The ASF licenses this file
# to you under the Apache License, Version 2.0 (the
# "License"); you may not use this file except in compliance
# with the License.  You may obtain a copy of the License at
#
#   http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing,
# software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
# KIND, either express or implied.  See the License for the
# specific language governing permissions and limitations
# under the License.

# This program generates the PFOR pages and value files in this directory
#
# Requirements
# Python 3.8 or later, standard library only
#
# Usage
# python3 regen.py [output_dir]
#
# The output directory defaults to the directory of this script. README.md
# describes the columns and the page families.
#
# The format leaves the frame of reference, the bit width and the delta choice
# to the writer. The planner below reproduces one encoder's frame search and
# delta choices so the pages it writes match the committed files byte for byte.

import os
import struct
import sys

NUM_VALUES = 2348
LOG_VECTOR_SIZE = 10
VECTOR_SIZE = 1 << LOG_VECTOR_SIZE
POSITION_BITS = 16
MAX_EXCEPTIONS = 1 << 15
FRAME_SEARCH_BITS = 8
DELTA_SAMPLE_TARGET = 128


# Columns


def xorshift32():
    state = 2463534242
    while True:
        state ^= (state << 13) & 0xFFFFFFFF
        state ^= state >> 17
        state ^= (state << 5) & 0xFFFFFFFF
        yield state


def to_signed(value, bits):
    value &= (1 << bits) - 1
    return value - (1 << bits) if value >> (bits - 1) else value


def sorted_smooth(i, r, s):
    s["x"] += next(r) % 7
    return s["x"]


def sorted_spikes(i, r, s):
    s["x"] += next(r) % 5 - 2
    return s["x"] + 5000000 if i % 509 == 0 else s["x"]


def random_walk(i, r, s):
    s["x"] += next(r) % 2001 - 1000
    return s["x"]


def cluster_low_outliers(i, r, s):
    return i if i % 97 == 0 else 1000000 + next(r) % 16


# Each entry is (name, starting x, value of i given the generator and state).
COLUMNS = [
    ("sorted_smooth", 1000, sorted_smooth),
    ("sorted_spikes", 1048576, sorted_spikes),
    ("random_walk", 0, random_walk),
    ("sawtooth", 0, lambda i, r, s: i * 37 % 1000),
    ("timestamps_jitter", 0, lambda i, r, s: 1600000000 + i * 1000 + next(r) % 50),
    ("constant", 0, lambda i, r, s: 42),
    ("constant_step", 0, lambda i, r, s: 7 * i),
    ("descending", 0, lambda i, r, s: 100000 - 3 * i),
    ("random_full", 0, lambda i, r, s: next(r)),
    ("cluster_low_outliers", 0, cluster_low_outliers),
]


def column_values(start_x, value_at):
    rng = xorshift32()
    state = {"x": start_x}
    return [to_signed(value_at(i, rng, state), 32) for i in range(NUM_VALUES)]


def widen(values):
    return [v * 1000003 + (1 << 40) for v in values]


# Planner


def best_width(histogram, n, bits):
    """Return (cost, width, exceptions) for the cheapest width; ties keep the narrower."""
    best = None
    above = n
    for b in range(bits + 1):
        above -= histogram[b]
        if above > MAX_EXCEPTIONS:
            continue
        cost = n * b + above * (POSITION_BITS + bits)
        if best is None or cost < best[0]:
            best = (cost, b, above)
    return best


def width_histogram(values, frame, bits):
    mask = (1 << bits) - 1
    histogram = [0] * (bits + 1)
    for v in values:
        histogram[((v - frame) & mask).bit_length()] += 1
    return histogram


def choose_frame_and_width(values, bits):
    """Return (cost, frame, width, exceptions).

    The minimum is costed exactly. Other frames are found by bucketing the range
    into at most 256 buckets and sliding a window of 2^w values over the bucket
    counts, counting only whole buckets as covered. The best window's frame is
    lowered onto the smallest value inside it and then costed exactly; it
    replaces the minimum only if strictly cheaper.
    """
    mask = (1 << bits) - 1
    n = len(values)
    lo = min(values)
    value_range = (max(values) - lo) & mask
    if value_range == 0:
        return (0, lo, 0, 0)

    shift = max(value_range.bit_length() - FRAME_SEARCH_BITS, 0)
    num_buckets = (value_range >> shift) + 1
    residuals = [(v - lo) & mask for v in values]
    counts = [0] * num_buckets
    for u in residuals:
        counts[u >> shift] += 1

    cost, width, exceptions = best_width(width_histogram(values, lo, bits), n, bits)
    if width == 0:
        return (cost, lo, 0, exceptions)

    prefix = [0]
    for c in counts:
        prefix.append(prefix[-1] + c)

    scan_cost = cost
    window = None
    for w in range(shift, bits + 1):
        k = min(1 << (w - shift), num_buckets)
        for s in range(num_buckets):
            end = min(s + k, num_buckets)
            outside = n - (prefix[end] - prefix[s])
            if outside > MAX_EXCEPTIONS:
                continue
            window_cost = n * w + outside * (POSITION_BITS + bits)
            if window_cost < scan_cost:
                scan_cost = window_cost
                window = (s, end)
        if k >= num_buckets:
            break
    if window is None:
        return (cost, lo, width, exceptions)

    window_lo = window[0] << shift
    window_hi = window[1] << shift if window[1] < num_buckets else None
    covered = [u for u in residuals
               if u >= window_lo and (window_hi is None or u < window_hi)]
    if not covered:
        return (cost, lo, width, exceptions)
    frame = to_signed(lo + min(covered), bits)
    if frame == lo:
        return (cost, lo, width, exceptions)

    exact = best_width(width_histogram(values, frame, bits), n, bits)
    if exact[0] < cost:
        return (exact[0], frame, exact[1], exact[2])
    return (cost, lo, width, exceptions)


def deltas_of(values, bits):
    """Backward differences; slot 0 is 0 because the start value carries values[0]."""
    return [0] + [to_signed(values[i] - values[i - 1], bits) for i in range(1, len(values))]


def zigzag(value, bits):
    return ((value << 1) ^ (value >> (bits - 1))) & ((1 << bits) - 1)


def estimate_delta_cost(values, bits):
    """Cost the zigzagged widths of a strided sample of the differences."""
    n = len(values)
    stride = max(1, n // DELTA_SAMPLE_TARGET)
    histogram = [0] * (bits + 1)
    sampled = 0
    for i in range(stride, n, stride):
        d = to_signed(values[i] - values[i - 1], bits)
        histogram[zigzag(d, bits).bit_length()] += 1
        sampled += 1
    if sampled == 0:
        return 0
    return best_width(histogram, sampled, bits)[0] * n // sampled


def plan_vector(values, bits, delta_enabled, force_delta, extra_delta_bits=0):
    """Return (delta, frame, width): delta is False or the list of differences."""
    cost, frame, width, _ = choose_frame_and_width(values, bits)
    plain = (False, frame, width)
    if not delta_enabled or (not force_delta and (len(values) < 2 or width == 0)):
        return plain

    overhead = bits + extra_delta_bits
    if not force_delta and estimate_delta_cost(values, bits) + overhead >= cost:
        return plain

    deltas = deltas_of(values, bits)
    delta_cost, delta_frame, delta_width, _ = choose_frame_and_width(deltas, bits)
    if force_delta or delta_cost + overhead < cost:
        return (deltas, delta_frame, delta_width)
    return plain


def plan_at_minimum(values, bits):
    """The frame is the vector's minimum and only the width is searched."""
    lo = min(values)
    _, width, _ = best_width(width_histogram(values, lo, bits), len(values), bits)
    return (False, lo, width)


# Vector and page layout


def le(value, nbytes):
    return (value & ((1 << (8 * nbytes)) - 1)).to_bytes(nbytes, "little")


def split_exceptions(stream, frame, width, bits):
    """Return the residuals to pack (0 where patched), the positions and the values."""
    mask = (1 << bits) - 1
    limit = (1 << width) - 1
    residuals, positions, patches = [], [], []
    for i, v in enumerate(stream):
        residual = (v - frame) & mask
        if residual > limit:
            positions.append(i)
            patches.append(v)
            residual = 0
        residuals.append(residual)
    return residuals, positions, patches


def pack_sequential(residuals, width):
    """LSB-first bit packing, one value after another."""
    packed = 0
    for i, u in enumerate(residuals):
        packed |= u << (i * width)
    return packed.to_bytes((len(residuals) * width + 7) // 8, "little")


def vector_bytes(frame, width, delta, start_value, packed, positions, patches, bits):
    nbytes = bits // 8
    out = bytearray(le(frame, nbytes))
    out.append(width | (0x80 if delta else 0))
    out += le(len(positions), 2)
    if delta:
        out += le(start_value, nbytes)
    out += packed
    for p in positions:
        out += le(p, 2)
    for v in patches:
        out += le(v, nbytes)
    return bytes(out)


def encode_vector(values, bits, plan):
    deltas, frame, width = plan
    stream = deltas if deltas else values
    residuals, positions, patches = split_exceptions(stream, frame, width, bits)
    return vector_bytes(frame, width, bool(deltas), values[0],
                        pack_sequential(residuals, width), positions, patches, bits)


def encode_page(values, bits, packing_mode, encode_one):
    vectors = [encode_one(values[s:s + VECTOR_SIZE])
               for s in range(0, len(values), VECTOR_SIZE)]
    out = bytearray(struct.pack("<BBBi", packing_mode, LOG_VECTOR_SIZE, bits // 8,
                                len(values)))
    offset = 4 * len(vectors)
    for v in vectors:
        out += le(offset, 4)
        offset += len(v)
    for v in vectors:
        out += v
    return bytes(out)


# FastLanes layout (packing mode 1) for full delta vectors of INT32

FL_ORDER = [0, 4, 2, 6, 1, 5, 3, 7]
LANES = 32
RUN_LENGTH = VECTOR_SIZE // LANES
MASK32 = 0xFFFFFFFF


def lane_base_coding(values):
    """Frame, width and residuals of the 31 gaps between consecutive run bases.

    The base of the run that starts at file index m * RUN_LENGTH is values[m * RUN_LENGTH - 1],
    and the first run's base is the start value, values[0].
    """
    bases = [values[0] & MASK32] + [values[m * RUN_LENGTH - 1] & MASK32 for m in range(1, LANES)]
    gaps = [(bases[m] - bases[m - 1]) & MASK32 for m in range(1, LANES)]
    frame = min(g - (1 << 32) if g >> 31 else g for g in gaps)
    residuals = [(g - frame) & MASK32 for g in gaps]
    return frame & MASK32, max(residuals).bit_length(), residuals


def lane_bases_bytes(frame, width, residuals):
    """A 4-byte frame, a 1-byte width, then the residuals packed LSB-first at that width."""
    stream = 0
    for i, r in enumerate(residuals):
        stream |= r << (i * width)
    packed = stream.to_bytes((len(residuals) * width + 7) // 8, "little")
    return struct.pack("<IB", frame, width) + packed


def lane_start(lane):
    return (lane % 16) * 64 + FL_ORDER[lane // 16] * 8


def lane_position(lane, k):
    return FL_ORDER[k // 8] * 16 + (k % 8) * 128 + lane


def transpose(deltas):
    """Position lane_position(l, k) holds the difference at index lane_start(l) + k."""
    grid = [0] * VECTOR_SIZE
    for lane in range(LANES):
        for k in range(LANES):
            grid[lane_position(lane, k)] = deltas[lane_start(lane) + k]
    return grid


def pack_fastlanes(residuals, width):
    """Pack position p as row p // 32 of container lane p % 32, in 32-bit words.

    Word j of lane l holds bits 32j to 32j + 31 of the lane's 32 values packed
    LSB-first, and is stored at word index 32j + l.
    """
    words = [0] * (LANES * width)
    for lane in range(LANES):
        stream = 0
        for row in range(LANES):
            stream |= residuals[row * LANES + lane] << (row * width)
        for j in range(width):
            words[j * LANES + lane] = (stream >> (32 * j)) & 0xFFFFFFFF
    return struct.pack("<%dI" % len(words), *words)


def encode_vector_fastlanes(values, force_delta):
    if len(values) != VECTOR_SIZE:
        return encode_vector(values, 32, plan_vector(values, 32, True, force_delta))
    frame_of_bases, base_width, base_residuals = lane_base_coding(values)
    bases = lane_bases_bytes(frame_of_bases, base_width, base_residuals)
    plan = plan_vector(values, 32, True, force_delta, len(bases) * 8)
    deltas, frame, width = plan
    if not deltas:
        return encode_vector(values, 32, plan)
    residuals, positions, patches = split_exceptions(transpose(deltas), frame, width, 32)
    # The packed lane bases sit between the start value and the container.
    return vector_bytes(frame, width, True, values[0],
                        bases + pack_fastlanes(residuals, width), positions, patches, 32)


# Output


def write(path, data):
    with open(path, "wb") as f:
        f.write(data)


def write_column(prefix, values, bits):
    fmt = "<%d%s" % (len(values), "i" if bits == 32 else "q")
    write(prefix + ".values", struct.pack(fmt, *values))

    def page(suffix, plan):
        write("%s.%s.page" % (prefix, suffix),
              encode_page(values, bits, 0, lambda v: encode_vector(v, bits, plan(v))))

    page("plain", lambda v: plan_at_minimum(v, bits))
    page("raw", lambda v: plan_vector(v, bits, False, False))
    page("auto", lambda v: plan_vector(v, bits, True, False))
    page("seq", lambda v: plan_vector(v, bits, True, True))


def main():
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.abspath(__file__))
    os.makedirs(out_dir, exist_ok=True)
    for name, start_x, value_at in COLUMNS:
        prefix = os.path.join(out_dir, name)
        values = column_values(start_x, value_at)
        write_column(prefix, values, 32)
        write_column(prefix + ".i64", widen(values), 64)
        for suffix, force_delta in (("fl", True), ("flauto", False)):
            write("%s.%s.page" % (prefix, suffix),
                  encode_page(values, 32, 1,
                              lambda v: encode_vector_fastlanes(v, force_delta)))


if __name__ == "__main__":
    main()
