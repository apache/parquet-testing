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

# Modular footer test files

These files carry a modular footer, the footer format proposed in
[parquet-format#622](https://github.com/apache/parquet-format/issues/622) and
defined by `ModularFooter.thrift` in
[parquet-format#623](https://github.com/apache/parquet-format/pull/623).

The modular footer is stored as an extension of the Thrift footer, using the
mechanism of
[BinaryProtocolExtensions.md](https://github.com/apache/parquet-format/blob/master/BinaryProtocolExtensions.md).
Each file is therefore still an ordinary `PAR1` file: a reader that does not
know the extension skips it and reads the Thrift footer. A reader that knows
it can read the same metadata from the modular footer and compare the two.

The proposal is under review, and this way of storing it in a `PAR1` file is
not part of it. The files follow `ModularFooter.thrift` as of commit `4b1ef8a`
of the pull request, with the one difference listed below, and will need to be
regenerated when it changes.

## Files

| File | Rows | Columns | Row groups | Contents |
|---|---|---|---|---|
| `penguins.parquet` | 344 | 8 | 1 | The Parquet file that Raincloud builds for the Palmer penguins dataset, converted as it is. ZSTD, every chunk dictionary encoded, a page index with one page per chunk, key/value metadata. |
| `kepler_pages.parquet` | 1000 | 13 | 4 | 13 columns of the Kepler dataset, one or more of each physical type except INT96. Snappy, 172 data pages with a page index, so the footer has page-level streams and statistics over pages. Three string columns have dictionaries; eight of their twelve chunks fall back to PLAIN part way. One column holds only nulls. |
| `kepler_wide.parquet` | 200 | 153 | 2 | All columns of the Kepler dataset: 306 chunks. ZSTD, no page index and no key/value metadata, so the footer has no page-level and no key/value streams. |

In all three, the Thrift footer has `column_orders` and statistics for most
chunks, so the modular footer has statistics over column chunks.

## Layout

The `ModularFooter` struct is the last part of the extension except for a
locator, which a reader finds from the end of the file. In these files the
metadata streams are in the extension too, so everything the modular footer
needs is at the end of the file:

```
"PAR1"
data pages, dictionary pages, page indexes          unchanged
FileMetaData, Thrift compact, without its STOP       <- start of the footer
08 FF FF 01                                          field header of the extension
ULEB128(payload length)
    metadata streams                                 payload
    ModularFooter, Thrift compact                    payload
    locator, 28 bytes                                payload
00                                                   STOP of FileMetaData
footer length, 4 bytes                               counts from the start of the footer
"PAR1"
```

Integers are little-endian, and CRC-32 is the checksum used for pages.

| Locator bytes | Content |
|---|---|
| 0–3 | Size of the `ModularFooter` struct, which ends where the locator starts |
| 4–7 | CRC-32 of the `ModularFooter` struct |
| 8–11 | CRC-32 of bytes 0–7 |
| 12–27 | `e8 86 64 cf 0d d2 47 2f a9 37 d8 83 dc 8e 44 c6`, which identifies the extension |

The last 37 bytes of a file (locator, STOP, footer length and magic) give the
place and size of the `ModularFooter` struct, so a reader can fetch it without
the rest of the Thrift footer.

The locator says nothing about the streams. A reader finds each one by its
`StreamLocation`, whose offset counts from the start of the file, as the
specification says. The only rule of this layout is that the `ModularFooter`
struct is in the extension; a stream could be anywhere in the file. In these
files every stream, the page-level ones included, is in the extension, and
together they fill the bytes between the payload length and the
`ModularFooter` struct.

## What the modular footer holds

The modular footer describes the same file as the Thrift footer in front of
it:

* `version` is 1. The specification has not allocated a value yet.
* Chunks are numbered column by column: with `G` row groups, the chunk of
  column `c` in row group `g` is chunk `c * G + g`. Each row group has one
  chunk per column, and `row_group_metadata` is present.
* Each stream is a sequence of uncompressed `DATA_PAGE_V2` pages with a CRC.
  PLAIN is the only encoding of the values: no stream has a dictionary page
  or delta-encoded pages, so the files do not test a reader's support for
  those. A nullable stream has RLE definition levels, also when it has no
  nulls. A stream without values is an empty byte range.
* Statistics over column chunks (`COLUMN_CHUNK`) come from the chunk
  statistics of the Thrift footer: `null_count`, `distinct_count`,
  `min_value`, `max_value` and the two exactness flags. The deprecated `min`
  and `max` are not used.
* When every chunk has an offset index, the footer has `page_index`,
  `page_metadata` and, if a chunk has a column index, statistics over pages
  (`PAGE`). `min_is_exact` and `max_is_exact` are null for every page, because
  a column index does not say whether its bounds are exact. `num_values` comes
  from the page headers.
* `is_fully_dictionary_encoded`, and the place and the stored and uncompressed
  sizes of each dictionary page, come from the page headers, not from the
  Thrift footer.
* `key_value_metadata_keys` and `key_value_metadata_values` hold the
  key/value metadata of the Thrift footer.

One difference from `ModularFooter.thrift` at the commit above: the schema
elements in `FileInfo.schema` are those of the Thrift footer without the
deprecated `converted_type`, `scale` and `precision`. Their `logicalType` is
kept. The converter gives an element that has a converted type and no logical
type the equivalent logical type; no file here needed that.

The modular footer has no place for some fields of the Thrift footer, such as
`encodings`, `encoding_stats`, bloom filter locations, size statistics and
sorting columns. They are still in the Thrift footer.

## Converting a file

[modular_footer_convert.cc](modular_footer_convert.cc) copies a Parquet file
and adds the extension. It needs only a C++17 compiler:

```
c++ -std=c++17 -O2 -o modular_footer_convert modular_footer_convert.cc
./modular_footer_convert input.parquet output.parquet
```

Every byte in front of the STOP of the input's `FileMetaData` is copied
unchanged, so the output reads like the input with any Parquet reader. The
program reads the page headers of every chunk and holds the file in memory.
It does not convert encrypted files, files with column chunks stored in other
files, or files whose chunks contain index pages.

## Data

The data comes from two datasets of
[Raincloud](https://github.com/spiraldb/raincloud) 0.3.2, both recorded in its
catalog as CC0-1.0:

* `palmer-archipelago-antarctica-penguin-data`: the
  [Palmer penguins](https://github.com/allisonhorst/palmerpenguins) data.
* `kepler-exoplanet-search-results`: the cumulative table of Kepler objects
  of interest of the
  [NASA Exoplanet Archive](https://exoplanetarchive.ipac.caltech.edu/docs/API_kepcandidate_columns.html).
  The files hold its first 1000 and 200 rows. In `kepler_pages.parquet`,
  `koi_fpflag_ss` is cast to boolean, `koi_score` to float and `ra` to
  decimal(9, 5), which adds the BOOLEAN, FLOAT and FIXED_LEN_BYTE_ARRAY
  columns.

[generate.py](generate.py) writes the three files from the Parquet files that
Raincloud builds. It was run with pyarrow 26.0.0:

```
RAINCLOUD_FORMATS=parquet raincloud build \
    palmer-archipelago-antarctica-penguin-data kepler-exoplanet-search-results
python generate.py <raincloud>/outputs/v2 ./modular_footer_convert .
```
