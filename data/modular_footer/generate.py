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

"""Writes the Parquet files of this directory. See README.md.

The data comes from two Raincloud datasets (https://github.com/spiraldb/raincloud),
built as Parquet:

    RAINCLOUD_FORMATS=parquet raincloud build \\
        palmer-archipelago-antarctica-penguin-data kepler-exoplanet-search-results

Usage:

    c++ -std=c++17 -O2 -o modular_footer_convert modular_footer_convert.cc
    python generate.py <raincloud>/outputs/v2 ./modular_footer_convert .
"""

import os
import subprocess
import sys
import tempfile

import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.parquet as pq

PENGUINS = "palmer-archipelago-antarctica-penguin-data"
KEPLER = "kepler-exoplanet-search-results"


def kepler_pages(kepler, path):
    """Four row groups of several pages each, with a page index, one column per physical type."""
    table = kepler.slice(0, 1000)
    columns = {
        "kepid": table["kepid"],
        "kepoi_name": table["kepoi_name"],
        "kepler_name": table["kepler_name"],
        "koi_disposition": table["koi_disposition"],
        "koi_vet_date": table["koi_vet_date"],
        "koi_count": table["koi_count"],
        "koi_num_transits": table["koi_num_transits"],
        "koi_fpflag_ss": pc.cast(table["koi_fpflag_ss"], pa.bool_()),
        "koi_period": table["koi_period"],
        "koi_score": pc.cast(table["koi_score"], pa.float32()),
        "ra": pc.cast(pc.round(table["ra"], 5), pa.decimal128(9, 5)),
        "koi_gmag_err": table["koi_gmag_err"],
        "koi_comment": table["koi_comment"],
    }
    pq.write_table(
        pa.table(columns),
        path,
        row_group_size=250,
        write_batch_size=50,
        data_page_size=256,
        dictionary_pagesize_limit=1024,
        use_dictionary=["kepler_name", "koi_disposition", "koi_comment"],
        compression="snappy",
        write_page_index=True,
    )


def kepler_wide(kepler, path):
    """All 153 columns in two row groups, without a page index or key/value metadata."""
    pq.write_table(
        kepler.slice(0, 200),
        path,
        row_group_size=100,
        compression="zstd",
        write_page_index=False,
        store_schema=False,
    )


def main(raincloud, converter, out):
    def source(name):
        return os.path.join(raincloud, name, "parquet", name + ".parquet")

    def convert(input_path, name):
        subprocess.run([converter, input_path, os.path.join(out, name)], check=True)

    convert(source(PENGUINS), "penguins.parquet")
    kepler = pq.read_table(source(KEPLER))
    with tempfile.TemporaryDirectory() as tmp:
        for name, write in [("kepler_pages.parquet", kepler_pages),
                            ("kepler_wide.parquet", kepler_wide)]:
            path = os.path.join(tmp, name)
            write(kepler, path)
            convert(path, name)


if __name__ == "__main__":
    main(*sys.argv[1:])
