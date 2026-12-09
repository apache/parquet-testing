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

# FINITE_VECTOR files

These two files contain the same schema and six rows using the
[FINITE_VECTOR logical type](https://github.com/apache/parquet-format/pull/624).
Both are uncompressed and contain one row group. Every vector also carries `ConvertedType.LIST`.

| File | Contents |
|------|----------|
| `finite_vector_v1.parquet` | V1 data pages, PLAIN and dictionary values; `vector_float` splits rows across pages (3, 4, and 23 values per page). |
| `finite_vector_v2.parquet` | V2 pages, PLAIN, dictionary, DELTA_BINARY_PACKED, DELTA_BYTE_ARRAY and RLE values. |

## Schema and data

The root message is `m`. Fields appear in the order below; all groups and elements are required
except `vector_nullable`. Each vector has the canonical three-level structure:

```text
required group <name> (FINITE_VECTOR(<length>)) {
  repeated group list { required <element-type> element; }
}
```

For row `i = 0..5`:

| Column | Length | Element type | Value |
|--------|--------|--------------|-------|
| `vector_float` | 5 | FLOAT | `[i + 0.5, -0.0, 2^-149, -0.25, 100.0]` |
| `vector_flba` | 2 | FIXED_LEN_BYTE_ARRAY(2), FLOAT16 | `[-0.0, 2^-24]` |
| `vector_i64` | 2 | INT64 | `[9, 10]` |
| `vector_i32` | 1 | INT32 | `[i]` |
| `vector_short` | 1 | INT32, INTEGER(16,true) | `[-7]` |
| `vector_unsigned_long` | 1 | INT64, INTEGER(64,false) | `[18446744073709551615]` |
| `vector_int_decimal` | 1 | INT32, DECIMAL(9,2) | `[1.25]` |
| `vector_flba_decimal` | 1 | FIXED_LEN_BYTE_ARRAY(4), DECIMAL(9,2) | `[317.44]` |
| `vector_decimal64` | 1 | INT64, DECIMAL(18,2) | `[1234567890123456.78]` |
| `vector_boolean` | 2 | BOOLEAN | `[true, false]` |
| `vector_nested.vec` | 2 | INT32 | `[7, 8]` |
| `vector_nullable` | 2 | INT32 | Null for `i < 2`, otherwise `[7, 8]` |

`vector_nested` is a required struct with one required vector field named `vec`.

These files were written with parquet-java using the `FINITE_VECTOR` implementation from
https://github.com/apache/parquet-java/pull/3876.
