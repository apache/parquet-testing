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

"""Generate and check the fixtures described in footer_edge_cases.md."""

import argparse
import copy
import io
import math
import struct
from collections import Counter
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq
import thriftpy2
from thriftpy2.protocol.compact import TCompactProtocol
from thriftpy2.transport import TMemoryBuffer


class EmptyStopLists(TCompactProtocol):
    def _write_collection_begin(self, element_type, size):
        if size == 0:
            self._write_ubyte(0)  # Empty list<STOP>, rather than list<declared type>.
        else:
            super()._write_collection_begin(element_type, size)


def encode(value, protocol=TCompactProtocol):
    buffer = TMemoryBuffer()
    value.write(protocol(buffer))
    return buffer.getvalue()


def decode(data, cls):
    value = cls()
    value.read(TCompactProtocol(TMemoryBuffer(data)))
    return value


def footer(data):
    length = struct.unpack("<I", data[-8:-4])[0]
    return data[:-8-length], decode(data[-8-length:-8], parquet.FileMetaData)


def with_footer(body, metadata, protocol=TCompactProtocol):
    encoded = encode(metadata, protocol)
    return body + encoded + struct.pack("<I", len(encoded)) + b"PAR1"


def write_table(table, **options):
    buffer = io.BytesIO()
    pq.write_table(table, buffer, compression="NONE", store_schema=False, **options)
    return buffer.getvalue()


def save(directory, name, data):
    path = output / directory / (name + ".parquet")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    assert data[:4] == data[-4:] == b"PAR1"
    print(f"{path.relative_to(output)}: {len(data)} bytes")


def read(data):
    # ParquetFile supports duplicate names when all columns are read by position.
    return pq.ParquetFile(io.BytesIO(data)).read()


def pages(data, chunk):
    md = chunk.meta_data
    position = (md.dictionary_page_offset if md.dictionary_page_offset is not None
                else md.data_page_offset)
    end = position + md.total_compressed_size
    while position < end:
        buffer = TMemoryBuffer(data[position:end])
        header = parquet.PageHeader()
        header.read(TCompactProtocol(buffer))
        header_size = end - position - len(buffer.getvalue())
        yield header, data[position+header_size:position+header_size+header.compressed_page_size]
        position += header_size + header.compressed_page_size
    assert position == end


def generate():
    # Closing a writer without writing a table produces no row groups. Writing
    # an empty table instead can produce one row group containing zero rows.
    schema = pa.schema([pa.field("a", pa.int32()),
                        pa.field("nested", pa.struct([pa.field("b", pa.int64())]))])
    buffer = io.BytesIO()
    with pq.ParquetWriter(buffer, schema, compression="NONE", store_schema=False):
        pass
    empty = buffer.getvalue()
    body, metadata = footer(empty)
    assert metadata.num_rows == 0 and metadata.row_groups == []
    assert len(read(empty).schema) == 2
    assert pq.ParquetFile(io.BytesIO(empty)).metadata.num_columns == 2
    save("data", "no_row_groups", empty)
    metadata.key_value_metadata = []
    stop_empty = with_footer(body, metadata, EmptyStopLists)
    differences = [(a, b) for a, b in zip(encode(metadata), encode(metadata, EmptyStopLists)) if a != b]
    assert differences == [(0x0c, 0), (0x0c, 0)]  # row_groups and key_value_metadata.
    assert footer(stop_empty)[1].row_groups == []
    assert footer(stop_empty)[1].key_value_metadata == []
    assert read(stop_empty).num_rows == 0
    assert len(read(stop_empty).schema) == 2
    save("data", "no_row_groups_empty_lists", stop_empty)

    duplicate = pa.Table.from_arrays(
        [pa.array([1, 2, 3], pa.int32()), pa.array([10, 20, 30], pa.int32())],
        names=["a", "a"])
    data = write_table(duplicate, use_dictionary=False)
    actual = read(data)
    assert actual.column_names == ["a", "a"]
    assert actual.column(0).to_pylist() == [1, 2, 3]
    assert actual.column(1).to_pylist() == [10, 20, 30]
    save("data", "duplicate_column_names", data)

    maps = pa.table({"m": pa.array([[(1, 10), (2, None)], [], None],
                                   pa.map_(pa.int32(), pa.int32()))})
    body, metadata = footer(write_table(maps, use_dictionary=False))
    for node in metadata.schema:
        node.logicalType = None
        if node.name == "key_value":
            node.converted_type = parquet.ConvertedType.MAP_KEY_VALUE
    assert metadata.schema[1].converted_type == parquet.ConvertedType.MAP
    assert metadata.schema[2].converted_type == parquet.ConvertedType.MAP_KEY_VALUE
    data = with_footer(body, metadata)
    assert read(data).column(0).to_pylist() == [[(1, 10), (2, None)], [], None]
    save("data", "legacy_map_key_value", data)

    floats = pa.table({"id": pa.array(range(5), pa.int64()),
                       "f": pa.array([1, 2, math.nan, 20, 30], pa.float32()),
                       "d": pa.array([1, 2, math.nan, 20, 30], pa.float64())})
    data = write_table(floats, use_dictionary=False, row_group_size=3, write_page_index=True)
    _, metadata = footer(data)
    assert len(metadata.row_groups) == 2
    assert all(order.TYPE_ORDER is not None for order in metadata.column_orders)
    for rg in metadata.row_groups:
        for i, code in [(1, "f"), (2, "d")]:
            chunk = rg.columns[i]
            stats = chunk.meta_data.statistics
            expected = (1, 2) if rg is metadata.row_groups[0] else (20, 30)
            assert stats.nan_count is None
            assert (struct.unpack("<"+code, stats.min_value)[0],
                    struct.unpack("<"+code, stats.max_value)[0]) == expected
            index = decode(data[chunk.column_index_offset:
                                chunk.column_index_offset+chunk.column_index_length], parquet.ColumnIndex)
            assert index.nan_counts is None
            assert struct.unpack("<"+code, index.min_values[0])[0] == expected[0]
            assert struct.unpack("<"+code, index.max_values[0])[0] == expected[1]
    assert math.isnan(read(data).column("d")[2].as_py())
    assert math.isnan(read(data).column("f")[2].as_py())
    save("data", "nan_excluding_stats", data)

    strings = ["same"] * 16 + ["target"] + [f"v{i}" for i in range(17, 32)]
    data = write_table(pa.table({"s": strings}), use_dictionary=True,
                       dictionary_pagesize_limit=1, write_batch_size=16, data_page_size=64)
    body, metadata = footer(data)
    chunk = metadata.row_groups[0].columns[0]
    assert set(chunk.meta_data.encodings) == {
        parquet.Encoding.PLAIN, parquet.Encoding.RLE, parquet.Encoding.RLE_DICTIONARY}
    headers = list(pages(data, chunk))
    encodings = Counter(h.data_page_header.encoding for h, _ in headers
                        if h.type == parquet.PageType.DATA_PAGE)
    assert encodings[parquet.Encoding.RLE_DICTIONARY] > 0
    assert encodings[parquet.Encoding.PLAIN] > 0
    dictionary = next(payload for h, payload in headers if h.type == parquet.PageType.DICTIONARY_PAGE)
    assert dictionary == struct.pack("<I", 4) + b"same"
    for stats, name in [(None, "dictionary_fallback_no_encoding_stats"),
                        ([], "dictionary_fallback_empty_encoding_stats")]:
        chunk.meta_data.encoding_stats = stats
        data = with_footer(body, metadata)
        assert read(data).column(0).to_pylist() == strings
        assert footer(data)[1].row_groups[0].columns[0].meta_data.encoding_stats == stats
        save("data", name, data)

    # Each compatibility fixture changes one footer property of the same file.
    # Pages remain intact, so the unaffected column can still be projected by
    # readers that support the particular metadata defect.
    base = write_table(pa.table({"a": pa.array([1, 2, 3, 4], pa.int32()),
                                "b": pa.array([10, 20, 30, 40], pa.int32())}),
                       use_dictionary=False, row_group_size=2, write_page_index=True)
    body, original = footer(base)
    for name in ["column_chunks_reordered", "column_chunk_empty_path",
                 "column_chunk_missing_metadata", "column_chunk_unmatched_path",
                 "column_chunk_duplicate_path", "leaf_num_children_zero",
                 "incomplete_page_index"]:
        md = copy.deepcopy(original)
        for rg in md.row_groups:
            if name == "column_chunks_reordered":
                rg.columns.reverse()
                assert [c.meta_data.path_in_schema for c in rg.columns] == [["b"], ["a"]]
            elif name == "column_chunk_empty_path":
                rg.columns[0].meta_data.path_in_schema = []
            elif name == "column_chunk_missing_metadata":
                rg.columns[0].meta_data = None
            elif name == "column_chunk_unmatched_path":
                rg.columns[0].meta_data.path_in_schema = ["missing"]
            elif name == "column_chunk_duplicate_path":
                rg.columns[1].meta_data.path_in_schema = ["a"]
            elif name == "incomplete_page_index":
                assert rg.columns[0].column_index_offset is not None
                rg.columns[0].column_index_length = None
        if name == "leaf_num_children_zero":
            md.schema[1].num_children = 0
        data = with_footer(body, md)
        assert footer(data)[1] == md
        assert footer(data)[0] == body
        save("bad_data", name, data)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("thrift", help="parquet-format/src/main/thrift/parquet.thrift")
    parser.add_argument("--output", type=Path, default=Path(__file__).resolve().parent.parent)
    args = parser.parse_args()
    output = args.output
    parquet = thriftpy2.load(args.thrift, module_name="footer_edge_cases_thrift")
    generate()
