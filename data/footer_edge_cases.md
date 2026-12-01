<!--
  ~ Licensed to the Apache Software Foundation (ASF) under one
  ~ or more contributor license agreements.  See the NOTICE file
  ~ distributed with this work for additional information
  ~ regarding copyright ownership.  The ASF licenses this file
  ~ to you under the Apache License, Version 2.0 (the
  ~ "License"); you may not use this file except in compliance
  ~ with the License.  You may obtain a copy of the License at
  ~
  ~   http://www.apache.org/licenses/LICENSE-2.0
  ~
  ~ Unless required by applicable law or agreed to in writing,
  ~ software distributed under the License is distributed on an
  ~ "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
  ~ KIND, either express or implied.  See the License for the
  ~ specific language governing permissions and limitations
  ~ under the License.
  -->

# Footer edge cases

These small, synthetic files exercise footer details that can be missed by a
metadata parser or a reader that uses metadata for pruning. The files are
uncompressed. [footer_edge_cases.py](footer_edge_cases.py) generates them and
checks their metadata and, for files in `data/`, their decoded values.

## Files in `data/`

### No row groups

`no_row_groups.parquet` has zero rows and **no row groups**, with this schema:

```
message schema {
  optional int32 a;
  optional group nested {
    optional int64 b;
  }
}
```

A reader must obtain the two leaf columns from the schema even though there is
no row group from which to count column chunks. This differs from a file with
one row group containing zero rows, and from files with empty data pages.

`no_row_groups_empty_lists.parquet` has the same schema and rows, but both its
`row_groups` and explicitly present `key_value_metadata` lists use an empty
Thrift Compact `list<STOP>` header (`0x00`), instead of an empty `list<struct>`
header (`0x0c`). There are no elements to decode. The nonempty `column_orders`
list still has one entry for each of the two schema leaves.

### Duplicate sibling names

`duplicate_column_names.parquet` has two optional INT32 columns both named `a`.
Their values, by column ordinal, are `[1, 2, 3]` and `[10, 20, 30]`. Both column
chunks have `path_in_schema = ["a"]`; they are distinguished by position. Name
lookup can report ambiguity, but reading all columns by position must not
silently substitute one chunk for the other.

### Legacy map annotations

`legacy_map_key_value.parquet` uses only converted types, without `logicalType`:

```
message schema {
  optional group m (MAP) {
    repeated group key_value (MAP_KEY_VALUE) {
      required int32 key;
      optional int32 value;
    }
  }
}
```

Its rows are `[(1, 10), (2, null)]`, an empty map, and a null map. The
`MAP_KEY_VALUE` annotation identifies the entries of the enclosing map; the
entry group must not become another MAP when converted types are normalized.
The required key also distinguishes this from `incorrect_map_schema.parquet`.

### Legacy FLOAT/DOUBLE statistics without `nan_count`

`nan_excluding_stats.parquet` has optional INT64 column `id` and optional FLOAT
and DOUBLE columns `f` and `d`. Both floating columns contain the same values:

| Row group | IDs | Values | Min / max in chunk statistics and column index |
|-----------|-----|--------|------------------------------------------------|
| 0 | 0, 1, 2 | 1, 2, NaN | 1 / 2 |
| 1 | 3, 4 | 20, 30 | 20 / 30 |

The column order is `TYPE_ORDER`. Neither chunk statistics nor column indexes
have NaN counts. This represents legacy writer behavior; current writers are
required to write `nan_count`. It complements `floating_orders_nan_count.parquet`,
which exercises explicit counts and newer column orders.

Readers must not infer that a NaN is absent from a legacy row group just because
its min and max are finite. In an engine that orders NaN above all numbers,
`d > 15` and `f > 15` must retain IDs `2, 3, 4`; in all engines, a full scan
must preserve the NaN in both columns at ID `2`. The generator checks the finite
bounds and missing counts at both the chunk and column-index levels.

When these fixtures were added, PyArrow 26.0.1 and DuckDB 2.0.1 preserved all
five rows in a full scan. DuckDB 2.0.1 returned only IDs `3, 4` for `d > 15` or
`f > 15` with filter pushdown enabled, and no rows for `isnan(d) AND isnan(f)`.
Disabling both `filter_pushdown` and `statistics_propagation` returned the
expected IDs. These are regression inputs, not a claim that all existing
readers already apply the legacy-statistics rules correctly.

### Dictionary fallback with absent or empty encoding statistics

`dictionary_fallback_no_encoding_stats.parquet` and
`dictionary_fallback_empty_encoding_stats.parquet` each have one optional STRING
column `s`, one row group, and 32 rows. Their pages and values are identical:

- Rows 0 through 15 contain `"same"`, in an `RLE_DICTIONARY` data page.
- Row 16 contains `"target"` and rows 17 through 31 contain `"v17"` through
  `"v31"`, in PLAIN data pages after dictionary fallback.
- The dictionary page is PLAIN and contains only `"same"`. In particular,
  `"target"` does not occur in the dictionary.

The first file omits `encoding_stats`; the second sets it to an empty list.
The `encodings` list contains PLAIN, RLE and RLE_DICTIONARY in both files. Neither
an absent nor an empty `encoding_stats` list proves that all data pages are
dictionary encoded. A filter `s = 'target'` must return one row even though
there is no matching dictionary value. The generator decodes the actual page
headers and dictionary payload to verify that fallback really occurred.

## Files in `bad_data/`

These files deliberately violate metadata conventions. They test compatibility
and error handling; readers are allowed to reject them. They do not prescribe
one recovery policy for every implementation.

Each starts from the same file: optional INT32 columns `a` and `b`, with values
`a = [1, 2, 3, 4]` and `b = [10, 20, 30, 40]`, split into two row groups of two
rows. Column and offset indexes are present. The generator changes only the
footer, leaving all page and index bytes intact.

| File | Footer change |
|------|---------------|
| `column_chunks_reordered.parquet` | Each row group's chunk list is `[b, a]`, while the schema remains `[a, b]`. Paths and page offsets still identify the original columns. |
| `column_chunk_empty_path.parquet` | The first chunk of each row group has an empty `path_in_schema`. |
| `column_chunk_missing_metadata.parquet` | The first chunk of each row group has no `meta_data`, encrypted metadata, or external file reference. |
| `column_chunk_unmatched_path.parquet` | The first chunk of each row group claims path `["missing"]`, which is absent from the schema. |
| `column_chunk_duplicate_path.parquet` | The second chunk of each row group claims `["a"]`, duplicating the first chunk's path. |
| `leaf_num_children_zero.parquet` | The primitive schema element `a` has both physical type INT32 and explicitly set `num_children = 0`. |
| `incomplete_page_index.parquet` | The first chunk of each row group has `column_index_offset` but no `column_index_length`. Its offset index is unchanged. |

The two row groups help exercise row counting and projection when a reader
supports reading unaffected columns despite another chunk's metadata defect.
For reordered chunks, path-based recovery and positional interpretation produce
different values; callers must choose their compatibility policy explicitly.

## Regeneration

Use Python 3.12, PyArrow 26.0.1 and thriftpy2 0.5.3. The generator takes the public
`parquet.thrift` schema from parquet-format commit
[`24102ed`](https://github.com/apache/parquet-format/blob/24102ed5c56e51b610a4897e5f79e76e43732d1d/src/main/thrift/parquet.thrift):

```sh
python -m pip install pyarrow==26.0.1 thriftpy2==0.5.3
python data/footer_edge_cases.py /path/to/parquet.thrift
```

Run from any directory; output defaults to the repository containing the
script. Use `--output /tmp/footer-fixtures` to generate into another directory.
The generator asserts the defining properties and reads every `data/` fixture
back with PyArrow. The footer mutations retain PyArrow's `created_by` value;
they are synthetic edits rather than unmodified writer output.
