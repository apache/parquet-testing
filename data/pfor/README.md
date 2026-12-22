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


# PFOR encoded pages

This directory holds raw PFOR pages, the page bytes an encoder writes for one INT32 or INT64 data
page before any compression, together with the values each page decodes to. They are the byte-level
reference for implementations of the PFOR encoding (`PFOR = 11`), its per-vector delta mode, and the
FastLanes layout for delta vectors. A reader must decode every page to its `.values` file.

The files are not Parquet files: they have no file metadata and no page header, only the encoded
values of one page.

## Columns

Every column has 2348 values: two full vectors of 1024 and a 300-value tail. The values come from
a `xorshift32` generator whose state starts at 2463534242 and advances only when `r()` is called:
`s ^= s << 13; s ^= s >> 17; s ^= s << 5`, all in wrapping 32-bit unsigned arithmetic, with `r()`
returning the new state. Each column starts its own generator, and all arithmetic wraps at 32 bits.

| Column | Value `i` |
|---|---|
| `sorted_smooth` | `x` starts at 1000; `x += r() % 7`; the value is `x` |
| `sorted_spikes` | `x` starts at 1048576; `x += (r() % 5) - 2`; the value is `x`, or `x + 5000000` when `i % 509 == 0` |
| `random_walk` | `x` starts at 0; `x += (r() % 2001) - 1000`; the value is `x` |
| `sawtooth` | `(i * 37) % 1000` |
| `timestamps_jitter` | `1600000000 + i * 1000 + r() % 50` |
| `constant` | `42` |
| `constant_step` | `7 * i` |
| `descending` | `100000 - 3 * i` |
| `random_full` | `r()`, as a signed 32-bit integer |
| `cluster_low_outliers` | `i` when `i % 97 == 0`, without calling `r()`; otherwise `1000000 + r() % 16` |

The INT64 form of a column multiplies each INT32 value by 1000003 and adds 2^40, in 64-bit
arithmetic. Among the pages without the delta mode, only the `.raw` pages of `cluster_low_outliers`
depend on the frame search.

## Files

For a column `<name>`, the `.i64` infix marks the INT64 form. Values are stored little-endian at
the column's own width.

| File | Contents |
|---|---|
| `<name>.values`, `<name>.i64.values` | The values the pages below decode to |
| `<name>.plain.page`, `<name>.i64.plain.page` | Delta mode off; each vector framed at its minimum |
| `<name>.raw.page`, `<name>.i64.raw.page` | Delta mode off; the frame of reference is searched |
| `<name>.auto.page`, `<name>.i64.auto.page` | Delta mode on; the encoder chooses per vector |
| `<name>.seq.page`, `<name>.i64.seq.page` | Delta mode forced on every vector, sequential layout |
| `<name>.fl.page` | Delta mode forced, FastLanes layout (packing mode 1); INT32 only |
| `<name>.flauto.page` | Delta mode on with the encoder choosing, FastLanes layout; INT32 only |

All pages use the default vector size of 1024. FastLanes pages exist only for INT32, since
packing mode 1 is defined only for INT32. In them, only full 1024-value delta vectors use the
FastLanes layout; plain vectors and the 300-value tail stay sequential. Each `.fl` page holds two
FastLanes vectors and a sequential tail vector. In the `.flauto` pages of `constant`, `random_full`
and `cluster_low_outliers` the encoder differences no vector, so those three pages declare packing
mode 1 but hold no FastLanes vector, which the specification allows.

A FastLanes vector stores its 31 lane bases bit-packed: a frame of reference, a bit width, and
the 31 frame-subtracted gaps (residuals of consecutive run-base differences).

## Writer choices

The format leaves the frame of reference, the bit width and the delta choice to the writer, so only
the `.plain` pages follow from the specification alone: the frame is the vector minimum and the
width is the one the specification's cost model selects, the narrower on a tie. The other pages also
record one encoder's frame search and, in `.auto` and `.flauto`, its choice of which vectors to
difference. Every reader must decode them. A writer that makes the same choices, as `regen.py` does,
reproduces them byte for byte; a writer that chooses differently still writes valid pages that
differ from these.

## Regenerating

`regen.py` writes every file in this directory. It needs Python 3.8 or later and nothing outside
the standard library:

```
python3 regen.py [output_dir]
```

The output directory defaults to this directory, and the files it writes are identical to the
committed ones.
