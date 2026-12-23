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

"""Generate the page CRC test files described in data/README.md ("Checksum Files").

Writes page CRCs with pyarrow (write_page_checksum=True), then makes the corrupt
variants by changing one byte inside a page body, leaving the page header and its
stored CRC as written. Readers that verify page CRCs must reject the corrupt
files; readers that don't will read changed values without an error.

Usage: python generate_checksum_files.py OUTDIR
Needs pyarrow (tested with 27.0.0).
"""
import io
import os
import sys

import pyarrow as pa
import pyarrow.parquet as pq

ROWS = 5120


# --- minimal Thrift compact protocol reader for PageHeader -------------------

def _varint(b, i):
    shift = val = 0
    while True:
        x = b[i]
        i += 1
        val |= (x & 0x7F) << shift
        shift += 7
        if not x & 0x80:
            return val, i


def _zigzag(v):
    return (v >> 1) ^ -(v & 1)


def _skip(b, i, t):
    if t in (1, 2):  # bool, value is in the field header
        return i
    if t == 3:  # byte
        return i + 1
    if t in (4, 5, 6):  # i16, i32, i64
        return _varint(b, i)[1]
    if t == 7:  # double
        return i + 8
    if t == 8:  # binary
        n, i = _varint(b, i)
        return i + n
    if t in (9, 10):  # list, set
        h = b[i]
        i += 1
        n, et = h >> 4, h & 0x0F
        if n == 15:
            n, i = _varint(b, i)
        for _ in range(n):
            i = i + 1 if et in (1, 2) else _skip(b, i, et)
        return i
    if t == 12:  # struct
        return _struct(b, i, {}, "")
    raise ValueError(f"unexpected thrift type {t}")


def _struct(b, i, fields, prefix):
    last = 0
    while True:
        h = b[i]
        i += 1
        if h == 0:
            return i
        delta, t = h >> 4, h & 0x0F
        if delta:
            fid = last + delta
        else:
            v, i = _varint(b, i)
            fid = _zigzag(v)
        last = fid
        key = f"{prefix}{fid}"
        if t == 12:
            i = _struct(b, i, fields, key + ".")
        elif t in (1, 2):
            fields[key] = t == 1
        else:
            start = i
            i = _skip(b, i, t)
            fields[key] = _zigzag(_varint(b, start)[0]) if t in (4, 5, 6) else (start, i)


def page_header(buf, offset):
    """Return (header_length, fields). Keys are Thrift field ids, nested with dots:
    1 type, 2 uncompressed_page_size, 3 compressed_page_size, 4 crc,
    8.5 / 8.6 v2 definition / repetition level byte lengths, 8.7 v2 is_compressed."""
    fields = {}
    end = _struct(buf, offset, fields, "")
    return end - offset, fields


PAGE_TYPES = {0: "DATA_PAGE", 2: "DICTIONARY_PAGE", 3: "DATA_PAGE_V2"}


def list_pages(buf):
    """Every page of every column chunk: dict(column, type, body_start, body_end, levels_len, crc)."""
    md = pq.ParquetFile(io.BytesIO(buf)).metadata
    out = []
    for rg in range(md.num_row_groups):
        for c in range(md.num_columns):
            cc = md.row_group(rg).column(c)
            off = cc.dictionary_page_offset if cc.has_dictionary_page else cc.data_page_offset
            end = off + cc.total_compressed_size
            while off < end:
                hlen, f = page_header(buf, off)
                start = off + hlen
                out.append({
                    "column": cc.path_in_schema,
                    "type": PAGE_TYPES[f["1"]],
                    "body_start": start,
                    "body_end": start + f["3"],
                    "levels_len": f.get("8.5", 0) + f.get("8.6", 0),
                    "compressed": f["2"] != f["3"] or f.get("8.7", False),
                    "crc": f["4"] & 0xFFFFFFFF if "4" in f else None,
                })
                off = start + f["3"]
    return out


# --- writing -----------------------------------------------------------------

def int32_table(optional_b):
    a = pa.array([i // 8 for i in range(ROWS)], pa.int32())
    b = pa.array([None if optional_b and i % 7 == 0 else (i * 31) % 1000 for i in range(ROWS)],
                 pa.int32())
    schema = pa.schema([pa.field("a", pa.int32(), nullable=False),
                        pa.field("b", pa.int32(), nullable=optional_b)])
    return pa.table([a, b], schema=schema)


def dict_table():
    longs = pa.array([i % 100 for i in range(1000)], pa.int64())
    binaries = pa.array([f"value-{i % 100}".encode() for i in range(1000)], pa.binary())
    schema = pa.schema([pa.field("long_field", pa.int64(), nullable=False),
                        pa.field("binary_field", pa.binary(), nullable=False)])
    return pa.table([longs, binaries], schema=schema)


def write(table, compression, data_page_version, use_dictionary):
    sink = io.BytesIO()
    pq.write_table(table, sink, compression=compression, use_dictionary=use_dictionary,
                   data_page_version=data_page_version, data_page_size=10 * 1024,
                   write_statistics=False, write_page_checksum=True, store_schema=False)
    return sink.getvalue()


def read_unverified(buf):
    return pq.read_table(io.BytesIO(buf), page_checksum_verification=False)


def corrupt_page(buf, page, original):
    """Add 1 to one byte of the page's values section (after any v2 levels), picked so that
    the file still decodes without CRC verification but reads different values. For
    compressed pages, try bytes from the middle outwards until one decompresses."""
    start = page["body_start"] + page["levels_len"]
    end = page["body_end"]
    mid = (start + end) // 2
    order = sorted(range(start, end), key=lambda i: (abs(i - mid), i))
    for i in order:
        b = bytearray(buf)
        b[i] = (b[i] + 1) & 0xFF
        b = bytes(b)
        try:
            if read_unverified(b).equals(original):
                continue
        except Exception:
            continue
        return b
    raise RuntimeError(f"no usable byte in {page}")


def data_pages(pages, column):
    return [p for p in pages if p["column"] == column and p["type"].startswith("DATA_PAGE")]


def two_page_corruption(buf, original):
    """Same layout as datapage_v1-corrupt-checksum.parquet: page 0 of "a" and page 1 of "b"."""
    pages = list_pages(buf)
    a, b = data_pages(pages, "a"), data_pages(pages, "b")
    assert len(a) >= 2 and len(b) >= 2, pages
    buf = corrupt_page(buf, a[0], original)
    return corrupt_page(buf, b[1], original)


def main(outdir):
    os.makedirs(outdir, exist_ok=True)
    files = {}

    v2 = int32_table(optional_b=True)
    files["datapage_v2-uncompressed-checksum.parquet"] = write(v2, "none", "2.0", False)
    files["datapage_v2-snappy-compressed-checksum.parquet"] = write(v2, "snappy", "2.0", False)
    files["datapage_v2-corrupt-checksum.parquet"] = two_page_corruption(
        files["datapage_v2-uncompressed-checksum.parquet"], v2)
    files["datapage_v2-snappy-compressed-corrupt-checksum.parquet"] = two_page_corruption(
        files["datapage_v2-snappy-compressed-checksum.parquet"], v2)

    v1 = int32_table(optional_b=False)
    files["datapage_v1-snappy-compressed-corrupt-checksum.parquet"] = two_page_corruption(
        write(v1, "snappy", "1.0", False), v1)

    d = dict_table()
    good = write(d, "snappy", "1.0", True)
    for page in [p for p in list_pages(good) if p["type"] == "DICTIONARY_PAGE"]:
        good = corrupt_page(good, page, d)
    files["rle-dict-snappy-corrupt-checksum.parquet"] = good

    for name, data in files.items():
        if "snappy" in name:  # pyarrow stores a v2 page uncompressed when snappy doesn't shrink it
            assert all(p["compressed"] for p in list_pages(data)), name
        with open(os.path.join(outdir, name), "wb") as f:
            f.write(data)
        print(name, len(data), "bytes")


if __name__ == "__main__":
    main(sys.argv[1])
