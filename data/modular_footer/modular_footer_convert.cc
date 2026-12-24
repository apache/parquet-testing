// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.

// Copies a Parquet file and adds a modular footer to it, as an extension of
// its Thrift footer. The data pages, page indexes and the fields of the Thrift
// footer are copied unchanged, so the output reads like the input with any
// Parquet reader. See README.md in this directory for the layout.
//
// The program has no dependencies:
//
//   c++ -std=c++17 -O2 -o modular_footer_convert modular_footer_convert.cc
//   ./modular_footer_convert input.parquet output.parquet
//
// The input is held in memory. Encrypted files and column chunks stored in
// other files are not supported.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

[[noreturn]] void Fail(const std::string& message) { throw std::runtime_error(message); }

void Check(bool ok, const char* message) {
  if (!ok) Fail(message);
}

// Little-endian encoding of the low `size` bytes of `value`.
std::string LE(uint64_t value, int size) {
  std::string out;
  for (int i = 0; i < size; ++i) out.push_back(static_cast<char>(value >> (8 * i)));
  return out;
}

uint32_t LoadLE32(const char* data) {
  uint32_t value = 0;
  for (int i = 3; i >= 0; --i) value = value << 8 | static_cast<uint8_t>(data[i]);
  return value;
}

// CRC-32 as used by Parquet page checksums (the gzip polynomial).
uint32_t Crc32(std::string_view data) {
  static const auto table = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  uint32_t crc = ~0u;
  for (unsigned char byte : data) crc = table[(crc ^ byte) & 0xff] ^ (crc >> 8);
  return ~crc;
}

int VarintSize(uint64_t value) {
  int size = 1;
  for (; value >= 0x80; value >>= 7) ++size;
  return size;
}

void PutVarint(std::string* out, uint64_t value) {
  for (; value >= 0x80; value >>= 7) out->push_back(static_cast<char>(value | 0x80));
  out->push_back(static_cast<char>(value));
}

// ---- Thrift compact protocol ----

enum : uint8_t {
  kTrue = 1,
  kFalse = 2,
  kByte = 3,
  kI16 = 4,
  kI32 = 5,
  kI64 = 6,
  kDouble = 7,
  kBinary = 8,
  kList = 9,
  kSet = 10,
  kStruct = 12,
};

// A decoded Thrift value. It borrows from the bytes it was read from.
struct Value {
  uint8_t type = 0;                           // compact protocol type
  int64_t number = 0;                         // bool and integer values
  std::string_view bytes;                     // binary values
  std::string_view raw;                       // the encoded value
  std::vector<std::pair<int, Value>> fields;  // struct fields, by field id
  std::vector<Value> items;                   // list and set elements

  const Value* Find(int id) const {
    for (const auto& [field, value] : fields) {
      if (field == id) return &value;
    }
    return nullptr;
  }
  bool Has(int id) const { return Find(id) != nullptr; }
  const Value& At(int id) const {
    const Value* value = Find(id);
    if (!value) Fail("Missing required Thrift field " + std::to_string(id));
    return *value;
  }
  int64_t Int(int id) const { return At(id).number; }
  int64_t IntOr(int id, int64_t fallback) const {
    const Value* value = Find(id);
    return value ? value->number : fallback;
  }
};

class Reader {
 public:
  explicit Reader(std::string_view in) : in_(in) {}

  // Number of bytes read so far.
  size_t position() const { return pos_; }

  Value ReadStruct(int depth = 0) {
    Check(depth < 64, "Thrift data is nested too deeply");
    Value value;
    value.type = kStruct;
    const size_t begin = pos_;
    int last = 0;
    for (;;) {
      const uint8_t head = Byte();
      if (head == 0) break;
      const int id = head >> 4 ? last + (head >> 4) : static_cast<int>(ZigZag());
      last = id;
      value.fields.emplace_back(id, ReadValue(head & 0x0f, depth));
    }
    value.raw = in_.substr(begin, pos_ - begin);
    return value;
  }

 private:
  Value ReadValue(uint8_t type, int depth) {
    if (type == kStruct) return ReadStruct(depth + 1);
    Value value;
    value.type = type;
    const size_t begin = pos_;
    switch (type) {
      case kTrue:
        value.number = 1;
        break;
      case kFalse:
        break;
      case kByte:
        value.number = static_cast<int8_t>(Byte());
        break;
      case kI16:
      case kI32:
      case kI64:
        value.number = ZigZag();
        break;
      case kDouble:
        Take(8);
        break;
      case kBinary:
        value.bytes = Take(Varint());
        break;
      case kList:
      case kSet: {
        const uint8_t head = Byte();
        const uint64_t size = head >> 4 == 15 ? Varint() : head >> 4;
        const uint8_t element = head & 0x0f;
        Check(size <= in_.size() - pos_, "Thrift list is longer than its data");
        value.items.reserve(size);
        for (uint64_t i = 0; i < size; ++i) {
          if (element == kTrue || element == kFalse) {
            // A bool in a list is one byte.
            Value& item = value.items.emplace_back();
            item.number = Byte() == kTrue;
            item.type = item.number ? kTrue : kFalse;
          } else {
            value.items.push_back(ReadValue(element, depth + 1));
          }
        }
        break;
      }
      default:
        Fail("Unsupported Thrift type " + std::to_string(type));
    }
    value.raw = in_.substr(begin, pos_ - begin);
    return value;
  }

  uint8_t Byte() {
    Check(pos_ < in_.size(), "Unexpected end of Thrift data");
    return static_cast<uint8_t>(in_[pos_++]);
  }
  std::string_view Take(uint64_t size) {
    Check(size <= in_.size() - pos_, "Unexpected end of Thrift data");
    pos_ += size;
    return in_.substr(pos_ - size, size);
  }
  uint64_t Varint() {
    uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 7) {
      const uint8_t byte = Byte();
      value |= static_cast<uint64_t>(byte & 0x7f) << shift;
      if (!(byte & 0x80)) return value;
    }
    Fail("Thrift varint is too long");
  }
  int64_t ZigZag() {
    const uint64_t value = Varint();
    return static_cast<int64_t>(value >> 1) ^ -static_cast<int64_t>(value & 1);
  }

  std::string_view in_;
  size_t pos_ = 0;
};

// Writes one struct. Begin/End nest a struct field, BeginItem/End a struct that
// is a list element, and Finish closes the outermost struct.
class Writer {
 public:
  void I32(int id, int64_t value) { Number(id, kI32, value); }
  void I64(int id, int64_t value) { Number(id, kI64, value); }
  void Bool(int id, bool value) { Field(id, value ? kTrue : kFalse); }
  void Byte(int id, int8_t value) {
    Field(id, kByte);
    out_.push_back(static_cast<char>(value));
  }
  void Binary(int id, std::string_view value) {
    Field(id, kBinary);
    PutVarint(&out_, value.size());
    out_ += value;
  }
  void Begin(int id) {
    Field(id, kStruct);
    last_.push_back(0);
  }
  void BeginItem() { last_.push_back(0); }
  void End() {
    out_.push_back(0);
    last_.pop_back();
  }
  void List(int id, uint8_t element, size_t size) {
    Field(id, kList);
    if (size < 15) {
      out_.push_back(static_cast<char>(size << 4 | element));
    } else {
      out_.push_back(static_cast<char>(0xf0 | element));
      PutVarint(&out_, size);
    }
  }
  // Writes a field as it was read.
  void Copy(int id, const Value& value) {
    Field(id, value.type);
    out_ += value.raw;
  }
  // Appends already encoded bytes, e.g. the elements of a list.
  void Raw(std::string_view encoded) { out_ += encoded; }
  std::string Finish() {
    out_.push_back(0);
    return std::move(out_);
  }

 private:
  void Number(int id, uint8_t type, int64_t value) {
    Field(id, type);
    PutVarint(&out_,
              static_cast<uint64_t>(value) << 1 ^ static_cast<uint64_t>(value >> 63));
  }
  void Field(int id, uint8_t type) {
    const int delta = id - last_.back();
    if (delta > 0 && delta <= 15) {
      out_.push_back(static_cast<char>(delta << 4 | type));
    } else {
      out_.push_back(static_cast<char>(type));
      PutVarint(&out_, static_cast<uint64_t>(id) << 1 ^ static_cast<uint64_t>(id >> 31));
    }
    last_.back() = id;
  }

  std::string out_;
  std::vector<int> last_{0};
};

// ---- Metadata streams ----

// How the values of a stream are stored in a PLAIN page.
enum class Kind { kBoolean, kFixed, kByteArray };

// The values of one stream. A value is its PLAIN encoding, or one byte (0 or 1)
// for a BOOLEAN; nullopt is a null.
using Values = std::vector<std::optional<std::string>>;

bool Any(const Values& values) {
  return std::any_of(values.begin(), values.end(),
                     [](const auto& v) { return v.has_value(); });
}

std::string Int32(int64_t value) { return LE(static_cast<uint64_t>(value), 4); }
std::string Int64(int64_t value) { return LE(static_cast<uint64_t>(value), 8); }
std::string Boolean(bool value) { return std::string(1, value ? '\1' : '\0'); }

// A stream's byte range. The offset counts from the first stream until the
// directory is written.
struct Location {
  int64_t offset = 0;
  int64_t length = 0;
};

// Appends one uncompressed DATA_PAGE_V2 of PLAIN values.
void AppendPage(std::string* out, Kind kind, bool nullable, const Values& values,
                size_t begin, size_t end) {
  std::string body;
  size_t nulls = 0;
  if (nullable) {
    // Definition levels of bit width 1, as RLE runs: (run length << 1), then the level.
    for (size_t i = begin; i < end;) {
      size_t run = i;
      while (run < end && values[run].has_value() == values[i].has_value()) ++run;
      PutVarint(&body, (run - i) << 1);
      body.push_back(values[i].has_value() ? 1 : 0);
      if (!values[i]) nulls += run - i;
      i = run;
    }
  }
  const size_t levels = body.size();
  size_t bit = 0;
  for (size_t i = begin; i < end; ++i) {
    if (!values[i]) {
      Check(nullable, "Null in a stream that is not nullable");
      continue;
    }
    const std::string& value = *values[i];
    if (kind == Kind::kBoolean) {
      if (bit % 8 == 0) body.push_back(0);
      if (value[0]) body.back() |= static_cast<char>(1 << (bit % 8));
      ++bit;
    } else {
      if (kind == Kind::kByteArray) body += LE(value.size(), 4);
      body += value;
    }
  }
  Check(body.size() <= INT32_MAX, "Stream page is too large");
  Writer header;
  header.I32(1, 3);  // type = DATA_PAGE_V2
  header.I32(2, static_cast<int64_t>(body.size()));
  header.I32(3, static_cast<int64_t>(body.size()));
  header.I32(4, static_cast<int32_t>(Crc32(body)));
  header.Begin(8);  // data_page_header_v2
  header.I32(1, static_cast<int64_t>(end - begin));
  header.I32(2, static_cast<int64_t>(nulls));
  header.I32(3, static_cast<int64_t>(end - begin));
  header.I32(4, 0);  // encoding = PLAIN
  header.I32(5, static_cast<int64_t>(levels));
  header.I32(6, 0);
  header.Bool(7, false);  // is_compressed
  header.End();
  *out += header.Finish();
  *out += body;
}

// Appends a stream: its values as a sequence of pages. No values, no bytes.
Location AppendStream(std::string* out, Kind kind, bool nullable, const Values& values) {
  const size_t max_values = kind == Kind::kByteArray ? 8192 : 1024;
  const size_t max_bytes = 64 << 10;
  Location location{static_cast<int64_t>(out->size()), 0};
  for (size_t begin = 0; begin < values.size();) {
    size_t end = begin, bytes = 0;
    while (end < values.size() && end - begin < max_values && bytes < max_bytes) {
      if (kind == Kind::kByteArray && values[end]) bytes += values[end]->size() + 4;
      ++end;
    }
    AppendPage(out, kind, nullable, values, begin, end);
    begin = end;
  }
  location.length = static_cast<int64_t>(out->size()) - location.offset;
  return location;
}

// ---- The input file ----

struct Leaf {
  int64_t type;         // parquet.Type
  int64_t type_length;  // of a FIXED_LEN_BYTE_ARRAY, else -1
  std::vector<std::string_view> path;
};

// Collects the leaves under schema element `index` and returns the index after its
// subtree.
size_t CollectLeaves(const std::vector<Value>& schema, size_t index,
                     std::vector<std::string_view>* path, std::vector<Leaf>* leaves) {
  Check(index < schema.size(), "Schema has fewer elements than its num_children say");
  Check(path->size() < 256, "Schema is nested too deeply");
  const Value& element = schema[index];
  const int64_t children = element.IntOr(5, 0);
  if (index != 0) path->push_back(element.At(4).bytes);
  size_t next = index + 1;
  if (index != 0 && children == 0) {
    Check(element.Has(1), "Schema leaf has no physical type");
    leaves->push_back({element.Int(1), element.IntOr(2, -1), *path});
  }
  for (int64_t i = 0; i < children; ++i) next = CollectLeaves(schema, next, path, leaves);
  if (index != 0) path->pop_back();
  return next;
}

// Writes the logical type that a SchemaElement's converted type stands for.
void WriteLogicalType(Writer* w, const Value& element) {
  const int64_t converted = element.Int(6);
  if (converted == 2) return;  // MAP_KEY_VALUE has no logical type
  const auto empty = [&](int id) {
    w->Begin(id);
    w->End();
  };
  w->Begin(10);  // logicalType
  switch (converted) {
    case 0:  // UTF8
      empty(1);
      break;
    case 1:  // MAP
      empty(2);
      break;
    case 3:  // LIST
      empty(3);
      break;
    case 4:  // ENUM
      empty(4);
      break;
    case 5:  // DECIMAL
      w->Begin(5);
      w->I32(1, element.IntOr(7, 0));  // scale
      w->I32(2, element.Int(8));       // precision
      w->End();
      break;
    case 6:  // DATE
      empty(6);
      break;
    case 7:   // TIME_MILLIS
    case 8:   // TIME_MICROS
    case 9:   // TIMESTAMP_MILLIS
    case 10:  // TIMESTAMP_MICROS
      w->Begin(converted <= 8 ? 7 : 8);
      w->Bool(1, true);  // isAdjustedToUTC
      w->Begin(2);       // unit
      empty(converted % 2 ? 1 : 2);
      w->End();
      w->End();
      break;
    case 11:  // UINT_8, UINT_16, UINT_32, UINT_64
    case 12:
    case 13:
    case 14:
    case 15:  // INT_8, INT_16, INT_32, INT_64
    case 16:
    case 17:
    case 18:
      w->Begin(10);
      w->Byte(1, static_cast<int8_t>(8 << ((converted - 11) % 4)));  // bitWidth
      w->Bool(2, converted >= 15);                                   // isSigned
      w->End();
      break;
    case 19:  // JSON
      empty(12);
      break;
    case 20:  // BSON
      empty(13);
      break;
    default:
      Fail("Converted type " + std::to_string(converted) + " has no logical type");
  }
  w->End();
}

// Writes a SchemaElement of the modular footer: the element of the Thrift
// footer without its deprecated converted_type, scale and precision. An
// element with a converted type and no logical type gets the logical type.
void WriteSchemaElement(Writer* w, const Value& element) {
  w->BeginItem();
  bool needs_logical_type = element.Has(6) && !element.Has(10);
  for (const auto& [id, value] : element.fields) {
    if (id >= 6 && id <= 8) continue;
    if (needs_logical_type && id > 10) {
      WriteLogicalType(w, element);
      needs_logical_type = false;
    }
    w->Copy(id, value);
  }
  if (needs_logical_type) WriteLogicalType(w, element);
  w->End();
}

struct Page {
  int64_t offset;
  int64_t num_values;
};

// One column chunk, as the modular footer describes it: an optional dictionary
// page and one run of data pages.
struct Chunk {
  const Value* column = nullptr;    // ColumnChunk
  const Value* metadata = nullptr;  // ColumnMetaData
  int64_t begin = 0;
  int64_t end = 0;
  int64_t dictionary_length = 0;        // 0 without a dictionary page
  int64_t dictionary_uncompressed = 0;  // header and uncompressed body
  int64_t data_offset = 0;
  int64_t data_uncompressed = 0;  // headers and uncompressed bodies
  bool fully_dictionary_encoded = false;
  std::vector<Page> pages;
  std::vector<int64_t> page_first_rows;  // within the row group, from the offset index
};

// Reads the page headers of a chunk. `data_end` is where the footer starts.
Chunk ReadChunk(std::string_view file, int64_t data_end, const Value& column) {
  Chunk chunk;
  chunk.column = &column;
  chunk.metadata = &column.At(3);
  const int64_t data_page_offset = chunk.metadata->Int(9);
  const int64_t dictionary_page_offset = chunk.metadata->IntOr(11, 0);
  // A chunk without data pages may have no data_page_offset.
  chunk.begin =
      dictionary_page_offset > 0 &&
              (dictionary_page_offset < data_page_offset || data_page_offset <= 0)
          ? dictionary_page_offset
          : data_page_offset;
  const int64_t size = chunk.metadata->Int(7);
  Check(chunk.begin >= 4 && chunk.begin <= data_end && size >= 0 &&
            size <= data_end - chunk.begin,
        "Column chunk lies outside the file's data");
  chunk.end = chunk.begin + size;
  bool only_dictionary_encoded = true;
  for (int64_t pos = chunk.begin; pos < chunk.end;) {
    Reader reader(file.substr(pos, chunk.end - pos));
    const Value header = reader.ReadStruct();
    const int64_t header_size = static_cast<int64_t>(reader.position());
    const int64_t type = header.Int(1);
    const int64_t uncompressed = header.Int(2);
    const int64_t compressed = header.Int(3);
    Check(uncompressed >= 0 && compressed >= 0 &&
              compressed <= chunk.end - pos - header_size,
          "Page extends past its column chunk");
    if (type == 2) {  // DICTIONARY_PAGE
      Check(pos == chunk.begin, "Dictionary page is not the first page of its chunk");
      chunk.dictionary_length = header_size + compressed;
      chunk.dictionary_uncompressed = header_size + uncompressed;
    } else if (type == 0 || type == 3) {  // DATA_PAGE, DATA_PAGE_V2
      const Value& data = header.At(type == 0 ? 5 : 8);
      const int64_t encoding = data.Int(type == 0 ? 2 : 4);
      // PLAIN_DICTIONARY or RLE_DICTIONARY
      only_dictionary_encoded &= encoding == 2 || encoding == 8;
      chunk.pages.push_back({pos, data.Int(1)});
      chunk.data_uncompressed += header_size + uncompressed;
    } else {
      Fail("Unsupported page type " + std::to_string(type));
    }
    pos += header_size + compressed;
  }
  chunk.data_offset = chunk.begin + chunk.dictionary_length;
  chunk.fully_dictionary_encoded = chunk.dictionary_length > 0 && only_dictionary_encoded;
  return chunk;
}

// Parses a Thrift struct stored in front of the footer, e.g. an OffsetIndex.
Value ReadIndex(std::string_view file, int64_t data_end, int64_t offset, int64_t length) {
  Check(offset >= 4 && offset <= data_end && length >= 0 && length <= data_end - offset,
        "Page index lies outside the file's data");
  return Reader(file.substr(offset, length)).ReadStruct();
}

// ---- Statistics ----

// A min or max stream exists per physical type. The slots are BOOLEAN, INT32,
// INT64, FLOAT, DOUBLE, BYTE_ARRAY and FIXED_LEN_BYTE_ARRAY.
constexpr int kBoundSlots = 7;
constexpr int kMinFields[kBoundSlots] = {7, 8, 9, 10, 11, 12, 21};
constexpr int kMaxFields[kBoundSlots] = {13, 14, 15, 16, 17, 18, 22};
constexpr Kind kBoundKinds[kBoundSlots] = {
    Kind::kBoolean, Kind::kFixed,     Kind::kFixed,    Kind::kFixed,
    Kind::kFixed,   Kind::kByteArray, Kind::kByteArray};

// The slot of a physical type, or -1 for INT96, which has no min/max streams.
int BoundSlot(int64_t type) {
  constexpr int slots[] = {0, 1, 2, -1, 3, 4, 5, 6};
  return type >= 0 && type < 8 ? slots[type] : -1;
}

// A min or max value of the Thrift footer as a stream value, or nullopt when
// it is absent or does not have the size of the column's type.
std::optional<std::string> Bound(const Leaf& leaf, const Value* value) {
  if (!value) return std::nullopt;
  const std::string_view bytes = value->bytes;
  switch (leaf.type) {
    case 0:  // BOOLEAN
      if (bytes.size() != 1) return std::nullopt;
      return Boolean(bytes[0] != 0);
    case 1:  // INT32
    case 4:  // FLOAT
      if (bytes.size() != 4) return std::nullopt;
      break;
    case 2:  // INT64
    case 5:  // DOUBLE
      if (bytes.size() != 8) return std::nullopt;
      break;
    case 6:  // BYTE_ARRAY
      break;
    case 7:  // FIXED_LEN_BYTE_ARRAY
      if (static_cast<int64_t>(bytes.size()) != leaf.type_length) return std::nullopt;
      break;
    default:
      return std::nullopt;
  }
  return std::string(bytes);
}

// A count of the Thrift footer as a stream value. Negative counts are unknown.
std::optional<std::string> Count(const Value* value) {
  if (!value || value->number < 0) return std::nullopt;
  return Int64(value->number);
}

// The values of one statistics set, one entry per range.
struct RangeStatistics {
  explicit RangeStatistics(size_t ranges)
      : null_count(ranges),
        nan_count(ranges),
        num_values(ranges),
        distinct_count(ranges),
        min_is_exact(ranges),
        max_is_exact(ranges) {
    for (auto& values : min) values.resize(ranges);
    for (auto& values : max) values.resize(ranges);
  }
  Values null_count, nan_count, num_values, distinct_count, min_is_exact, max_is_exact;
  Values min[kBoundSlots], max[kBoundSlots];
};

// The streams of a statistics set: RangeStatistics field ids and locations.
struct StatisticsSet {
  int range_kind;
  std::vector<std::pair<int, Location>> streams;
};

StatisticsSet AppendStatistics(std::string* out, int range_kind,
                               const RangeStatistics& s) {
  StatisticsSet set{range_kind, {}};
  const auto add = [&](int field, Kind kind, const Values& values,
                       bool required = false) {
    if (required || Any(values)) {
      set.streams.emplace_back(field, AppendStream(out, kind, /*nullable=*/true, values));
    }
  };
  add(3, Kind::kFixed, s.null_count);
  add(4, Kind::kFixed, s.nan_count);
  add(5, Kind::kFixed, s.num_values);
  add(6, Kind::kFixed, s.distinct_count);
  for (int slot = 0; slot < kBoundSlots; ++slot) {
    add(kMinFields[slot], kBoundKinds[slot], s.min[slot]);
    add(kMaxFields[slot], kBoundKinds[slot], s.max[slot]);
  }
  add(19, Kind::kBoolean, s.min_is_exact, /*required=*/true);
  add(20, Kind::kBoolean, s.max_is_exact, /*required=*/true);
  std::sort(set.streams.begin(), set.streams.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  return set;
}

// ---- Conversion ----

// The 16 bytes that end the extension and identify it.
constexpr unsigned char kMagic[16] = {0xe8, 0x86, 0x64, 0xcf, 0x0d, 0xd2, 0x47, 0x2f,
                                      0xa9, 0x37, 0xd8, 0x83, 0xdc, 0x8e, 0x44, 0xc6};

// The locator ends the extension: the size and CRC-32 of the ModularFooter
// struct in front of it, a CRC-32 of those eight bytes, and kMagic.
constexpr size_t kLocatorSize = 28;

std::string Convert(const std::string& input) {
  const std::string_view file(input);
  Check(file.size() >= 12 && file.substr(0, 4) == "PAR1", "Not a Parquet file");
  Check(file.substr(file.size() - 4) != "PARE", "Encrypted footers are not supported");
  Check(file.substr(file.size() - 4) == "PAR1", "Not a Parquet file");
  const uint32_t footer_length = LoadLE32(file.data() + file.size() - 8);
  Check(footer_length > 0 && footer_length <= file.size() - 12, "Invalid footer length");
  const int64_t footer_offset = static_cast<int64_t>(file.size() - 8 - footer_length);
  Reader footer_reader(file.substr(footer_offset, footer_length));
  const Value footer = footer_reader.ReadStruct();
  Check(footer_reader.position() == footer_length,
        "Footer length does not match FileMetaData");
  // The extension's field header, 08 FF FF 01, reads as field -16384.
  Check(!footer.Has(-16384), "The footer already has an extension");
  Check(!footer.Has(8) && !footer.Has(9), "Encrypted files are not supported");

  const std::vector<Value>& schema = footer.At(2).items;
  std::vector<Leaf> leaves;
  std::vector<std::string_view> path;
  Check(!schema.empty() && CollectLeaves(schema, 0, &path, &leaves) == schema.size(),
        "Schema has more elements than its num_children say");
  Check(!leaves.empty(), "The file has no columns");
  const size_t num_columns = leaves.size();
  const Value* column_orders = footer.Find(7);
  if (column_orders && column_orders->items.empty()) column_orders = nullptr;
  Check(!column_orders || column_orders->items.size() == num_columns,
        "column_orders does not have one entry per column");

  // Chunks are numbered column by column: chunk (column c, row group g) is c * num_groups
  // + g.
  const std::vector<Value>& groups = footer.At(4).items;
  const size_t num_groups = groups.size();
  const size_t num_chunks = num_columns * num_groups;
  Check(num_chunks <= INT32_MAX, "Too many column chunks");
  std::vector<Chunk> chunks(num_chunks);
  std::vector<int64_t> group_rows, group_first_rows, boundaries;
  int64_t num_rows = 0;
  for (size_t g = 0; g < num_groups; ++g) {
    const std::vector<Value>& columns = groups[g].At(1).items;
    Check(columns.size() == num_columns, "Row group does not have one chunk per column");
    const int64_t rows = groups[g].Int(3);
    Check(rows >= 0, "Negative row count");
    group_rows.push_back(rows);
    group_first_rows.push_back(num_rows);
    num_rows += rows;
    std::vector<std::pair<int64_t, int64_t>> ranges;
    for (size_t c = 0; c < num_columns; ++c) {
      const Value& column = columns[c];
      Check(!column.Has(1), "Column chunks in other files are not supported");
      Check(!column.Has(8) && !column.Has(9),
            "Encrypted column chunks are not supported");
      Chunk chunk = ReadChunk(file, footer_offset, column);
      const std::vector<Value>& chunk_path = chunk.metadata->At(3).items;
      Check(
          chunk.metadata->Int(1) == leaves[c].type &&
              chunk_path.size() == leaves[c].path.size() &&
              std::equal(chunk_path.begin(), chunk_path.end(), leaves[c].path.begin(),
                         [](const Value& a, std::string_view b) { return a.bytes == b; }),
          "Column chunk does not match its schema leaf");
      ranges.emplace_back(chunk.begin, chunk.end);
      chunks[c * num_groups + g] = std::move(chunk);
    }
    // Row group g occupies [boundaries[g], boundaries[g + 1]): it starts at its first
    // chunk and ends where the next row group starts. Bytes between its chunks, such as
    // the copy of the column metadata that some writers store after each chunk, are part
    // of it.
    std::sort(ranges.begin(), ranges.end());
    Check(boundaries.empty() || ranges.front().first >= boundaries.back(),
          "Row groups overlap or are not in file order");
    if (!boundaries.empty()) boundaries.pop_back();
    boundaries.push_back(ranges.front().first);
    int64_t end = ranges.front().first;
    for (const auto& [chunk_begin, chunk_end] : ranges) {
      Check(chunk_begin >= end, "Column chunks overlap");
      end = chunk_end;
    }
    boundaries.push_back(end);
  }
  if (boundaries.empty()) boundaries.push_back(0);
  Check(footer.Int(3) == num_rows, "num_rows does not match the row groups");

  // Page-level streams need the page locations of every chunk.
  bool page_streams = num_chunks > 0;
  bool page_statistics = false;
  size_t num_pages = 0;
  for (const Chunk& chunk : chunks) {
    page_streams &= chunk.column->Has(4) && chunk.column->Has(5);
    page_statistics |= chunk.column->Has(6) && chunk.column->Has(7);
    num_pages += chunk.pages.size();
  }
  Check(num_pages <= INT32_MAX, "Too many pages");
  if (page_streams) {
    for (size_t i = 0; i < num_chunks; ++i) {
      Chunk& chunk = chunks[i];
      const Value index =
          ReadIndex(file, footer_offset, chunk.column->Int(4), chunk.column->Int(5));
      const std::vector<Value>& locations = index.At(1).items;
      Check(locations.size() == chunk.pages.size(),
            "Offset index does not list the chunk's data pages");
      const int64_t rows = group_rows[i % num_groups];
      for (size_t j = 0; j < locations.size(); ++j) {
        const int64_t first_row = locations[j].Int(3);
        const int64_t next_row =
            j + 1 < locations.size() ? locations[j + 1].Int(3) : rows;
        Check(locations[j].Int(1) == chunk.pages[j].offset && first_row < next_row &&
                  (j > 0 || first_row == 0),
              "Offset index does not match the chunk's data pages");
        chunk.page_first_rows.push_back(first_row);
      }
    }
  }

  // The streams. `streams` holds their bytes, in the order they are appended.
  std::string streams;
  const auto fixed = [&](const Values& values, bool nullable = false) {
    return AppendStream(&streams, Kind::kFixed, nullable, values);
  };
  // One value per chunk.
  const auto per_chunk = [&](auto value) {
    Values values;
    for (const Chunk& chunk : chunks) values.emplace_back(value(chunk));
    return values;
  };
  // One value per dictionary page, in chunk order.
  const auto per_dictionary = [&](auto value) {
    Values values;
    for (const Chunk& chunk : chunks) {
      if (chunk.dictionary_length) values.emplace_back(value(chunk));
    }
    return values;
  };

  std::optional<Location> keys, key_values;
  if (const Value* entries = footer.Find(5)) {
    Values k, v;
    for (const Value& entry : entries->items) {
      k.emplace_back(std::string(entry.At(1).bytes));
      const Value* value = entry.Find(2);
      v.push_back(value ? std::optional(std::string(value->bytes)) : std::nullopt);
    }
    keys = AppendStream(&streams, Kind::kByteArray, false, k);
    key_values = AppendStream(&streams, Kind::kByteArray, true, v);
  }

  Values column_chunk_index;
  for (size_t c = 0; c < num_columns; ++c) {
    column_chunk_index.emplace_back(Int32(static_cast<int64_t>((c + 1) * num_groups)));
  }
  const Location column_chunk_index_stream = fixed(column_chunk_index);

  const Location dictionary_offsets =
      fixed(per_dictionary([](const Chunk& c) { return Int64(c.begin); }));
  const Location dictionary_lengths =
      fixed(per_dictionary([](const Chunk& c) { return Int64(c.dictionary_length); }));
  const Location dictionary_codecs =
      fixed(per_dictionary([](const Chunk& c) { return Int32(c.metadata->Int(4)); }));
  const Location dictionary_uncompressed_lengths = fixed(
      per_dictionary([](const Chunk& c) { return Int64(c.dictionary_uncompressed); }));

  const Location codecs =
      fixed(per_chunk([](const Chunk& c) { return Int32(c.metadata->Int(4)); }));
  int64_t next_dictionary = 0;
  const Values ids = per_chunk([&](const Chunk& c) {
    return c.dictionary_length ? std::optional(Int32(next_dictionary++)) : std::nullopt;
  });
  const Location dictionary_ids = fixed(ids, /*nullable=*/true);
  const Location fully_dictionary_encoded = AppendStream(
      &streams, Kind::kBoolean, false,
      per_chunk([](const Chunk& c) { return Boolean(c.fully_dictionary_encoded); }));
  const Location total_uncompressed_sizes =
      fixed(per_chunk([](const Chunk& c) { return Int64(c.data_uncompressed); }));
  const Location chunk_num_values =
      fixed(per_chunk([](const Chunk& c) { return Int64(c.metadata->Int(5)); }));
  const Location chunk_offsets =
      fixed(per_chunk([](const Chunk& c) { return Int64(c.data_offset); }));
  const Location compressed_sizes =
      fixed(per_chunk([](const Chunk& c) { return Int64(c.end - c.data_offset); }));

  Values values;
  for (int64_t rows : group_rows) values.emplace_back(Int64(rows));
  const Location row_group_num_rows = fixed(values);
  values.clear();
  for (int64_t boundary : boundaries) values.emplace_back(Int64(boundary));
  const Location row_group_offsets = fixed(values);

  // Statistics over column chunks. Ranges must not be empty, so a file with an
  // empty row group gets none.
  std::vector<StatisticsSet> statistics;
  std::optional<Location> chunk_first_row_indexes;
  const bool has_chunk_statistics =
      std::any_of(
          chunks.begin(), chunks.end(),
          [](const Chunk& c) {
            const Value* s = c.metadata->Find(12);
            return s && (s->Has(3) || s->Has(4) || s->Has(5) || s->Has(6) || s->Has(9));
          }) &&
      std::none_of(group_rows.begin(), group_rows.end(),
                   [](int64_t rows) { return rows == 0; });
  if (has_chunk_statistics) {
    values.clear();
    for (size_t i = 0; i < num_chunks; ++i) {
      values.emplace_back(Int64(group_first_rows[i % num_groups]));
    }
    chunk_first_row_indexes = fixed(values);
    RangeStatistics s(num_chunks);
    for (size_t i = 0; i < num_chunks; ++i) {
      const Value* legacy = chunks[i].metadata->Find(12);
      if (!legacy) continue;
      const Leaf& leaf = leaves[i / num_groups];
      s.null_count[i] = Count(legacy->Find(3));
      s.distinct_count[i] = Count(legacy->Find(4));
      s.nan_count[i] = Count(legacy->Find(9));
      // Min/max values mean nothing without a column order.
      const int slot = BoundSlot(leaf.type);
      if (!column_orders || slot < 0) continue;
      if ((s.max[slot][i] = Bound(leaf, legacy->Find(5))) && legacy->Has(7)) {
        s.max_is_exact[i] = Boolean(legacy->Int(7));
      }
      if ((s.min[slot][i] = Bound(leaf, legacy->Find(6))) && legacy->Has(8)) {
        s.min_is_exact[i] = Boolean(legacy->Int(8));
      }
    }
    statistics.push_back(AppendStatistics(&streams, /*COLUMN_CHUNK*/ 0, s));
  }

  // Page-level streams: the page layout of every chunk, and statistics over
  // pages from the column indexes.
  std::optional<Location> page_index, page_first_row_indexes, page_relative_offsets;
  if (page_streams) {
    Values index, first_rows, offsets;
    RangeStatistics s(num_pages);
    size_t page = 0;
    for (size_t i = 0; i < num_chunks; ++i) {
      const Chunk& chunk = chunks[i];
      const Leaf& leaf = leaves[i / num_groups];
      const size_t count = chunk.pages.size();
      std::optional<Value> column_index;
      if (chunk.column->Has(6) && chunk.column->Has(7)) {
        column_index =
            ReadIndex(file, footer_offset, chunk.column->Int(6), chunk.column->Int(7));
        Check(column_index->At(1).items.size() == count &&
                  column_index->At(2).items.size() == count &&
                  column_index->At(3).items.size() == count,
              "Column index does not match its offset index");
      }
      const Value* null_counts = column_index ? column_index->Find(5) : nullptr;
      const Value* nan_counts = column_index ? column_index->Find(8) : nullptr;
      Check((!null_counts || null_counts->items.size() == count) &&
                (!nan_counts || nan_counts->items.size() == count),
            "Column index does not match its offset index");
      const int slot = BoundSlot(leaf.type);
      for (size_t j = 0; j < count; ++j, ++page) {
        first_rows.emplace_back(
            Int64(group_first_rows[i % num_groups] + chunk.page_first_rows[j]));
        offsets.emplace_back(Int64(chunk.pages[j].offset - chunk.data_offset));
        s.num_values[page] = Int64(chunk.pages[j].num_values);
        if (null_counts) s.null_count[page] = Count(&null_counts->items[j]);
        if (nan_counts) s.nan_count[page] = Count(&nan_counts->items[j]);
        // A page of nulls has no bounds.
        if (!column_index || column_index->At(1).items[j].number || !column_orders ||
            slot < 0) {
          continue;
        }
        s.min[slot][page] = Bound(leaf, &column_index->At(2).items[j]);
        s.max[slot][page] = Bound(leaf, &column_index->At(3).items[j]);
      }
      index.emplace_back(Int32(static_cast<int64_t>(page)));
    }
    page_index = fixed(index);
    page_first_row_indexes = fixed(first_rows);
    page_relative_offsets = fixed(offsets);
    // The column index does not say whether a bound is exact, so min_is_exact
    // and max_is_exact are null for every page.
    if (page_statistics) statistics.push_back(AppendStatistics(&streams, /*PAGE*/ 1, s));
  }

  // The directory: a ModularFooter struct. `base` is the file offset of the first stream.
  const auto directory_at = [&](int64_t base) {
    Writer w;
    const auto stream = [&](int id, const Location& location) {
      w.Begin(id);
      w.I64(1, base + location.offset);
      w.I64(2, location.length);
      w.I32(3, 0);  // codec = UNCOMPRESSED
      w.End();
    };
    w.I32(1, 1);  // version
    w.Begin(2);   // file_info
    w.I32(1, static_cast<int64_t>(num_columns));
    w.I64(2, num_rows);
    w.List(3, kStruct, schema.size());
    for (const Value& element : schema) WriteSchemaElement(&w, element);
    if (const Value* created_by = footer.Find(6)) w.Binary(4, created_by->bytes);
    if (column_orders) {
      w.List(5, kStruct, column_orders->items.size());
      for (const Value& order : column_orders->items) w.Raw(order.raw);
    }
    w.End();
    w.Begin(3);  // data_layout
    stream(1, column_chunk_index_stream);
    if (page_index) stream(2, *page_index);
    w.End();
    w.Begin(4);  // dictionary_metadata
    stream(1, dictionary_offsets);
    stream(2, dictionary_lengths);
    stream(3, dictionary_codecs);
    if (dictionary_offsets.length) stream(4, dictionary_uncompressed_lengths);
    w.End();
    w.Begin(5);  // row_group_metadata
    stream(1, row_group_num_rows);
    stream(2, row_group_offsets);
    w.End();
    w.Begin(6);  // column_chunk_metadata
    stream(1, codecs);
    stream(2, dictionary_ids);
    stream(3, fully_dictionary_encoded);
    stream(4, total_uncompressed_sizes);
    stream(5, chunk_num_values);
    if (chunk_first_row_indexes) stream(6, *chunk_first_row_indexes);
    stream(7, chunk_offsets);
    stream(8, compressed_sizes);
    w.End();
    if (page_index) {
      w.Begin(7);  // page_metadata
      stream(1, *page_first_row_indexes);
      stream(2, *page_relative_offsets);
      w.End();
    }
    if (!statistics.empty()) {
      w.List(8, kStruct, statistics.size());  // row_range_statistics
      for (const StatisticsSet& set : statistics) {
        w.BeginItem();  // SharedRangeStatistics
        w.Begin(2);     // statistics
        w.I32(1, set.range_kind);
        for (const auto& [field, location] : set.streams) stream(field, location);
        w.End();
        w.End();
      }
    }
    if (keys) {
      stream(9, *keys);
      stream(10, *key_values);
    }
    return w.Finish();
  };

  // The extension is the last field of FileMetaData: it replaces the struct's
  // STOP byte. It holds the streams, the directory and the locator. A reader
  // finds the directory from the locator and each stream from its
  // StreamLocation, so the streams could be anywhere in the file; here they
  // are in the extension, in front of the directory. Stream offsets count from
  // the start of the file, so the size of the extension's length prefix has to
  // be known before the directory.
  const size_t stop = static_cast<size_t>(footer_offset) + footer_length - 1;
  std::string directory;
  size_t payload = 0;
  int64_t base = 0;
  int length_bytes = 1;
  for (;; ++length_bytes) {
    Check(length_bytes <= 5, "The extension is too large");
    base = static_cast<int64_t>(stop) + 4 + length_bytes;
    directory = directory_at(base);
    payload = streams.size() + directory.size() + kLocatorSize;
    if (VarintSize(payload) == length_bytes) break;
  }
  const size_t new_footer_length = footer_length - 1 + 4 + length_bytes + payload + 1;
  Check(new_footer_length <= INT32_MAX, "The footer is too large");

  std::string locator = LE(directory.size(), 4) + LE(Crc32(directory), 4);
  locator += LE(Crc32(locator), 4);
  locator.append(std::begin(kMagic), std::end(kMagic));
  Check(locator.size() == kLocatorSize, "Locator size");

  std::string output(file.substr(0, stop));
  output += std::string_view("\x08\xff\xff\x01", 4);
  PutVarint(&output, payload);
  output += streams;
  output += directory;
  output += locator;
  output.push_back(0);  // STOP of FileMetaData
  output += LE(new_footer_length, 4);
  output += "PAR1";

  size_t dictionaries = 0;
  for (const Chunk& chunk : chunks) dictionaries += chunk.dictionary_length > 0;
  std::printf(
      "columns %zu, row groups %zu, chunks %zu, dictionaries %zu, data pages %zu\n",
      num_columns, num_groups, num_chunks, dictionaries, num_pages);
  std::printf("chunk statistics %s, page streams %s, page statistics %s\n",
              has_chunk_statistics ? "yes" : "no", page_streams ? "yes" : "no",
              page_streams && page_statistics ? "yes" : "no");
  std::printf(
      "footer %u -> %zu bytes (streams %zu, directory %zu), streams at offset %lld\n",
      footer_length, new_footer_length, streams.size(), directory.size(),
      static_cast<long long>(base));
  return output;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "Usage: " << argv[0] << " input.parquet output.parquet\n";
    return 2;
  }
  try {
    std::ifstream in(argv[1], std::ios::binary);
    if (!in) Fail(std::string("Cannot open ") + argv[1]);
    const std::string input((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
    const std::string output = Convert(input);
    std::ofstream out(argv[2], std::ios::binary | std::ios::trunc);
    out.write(output.data(), static_cast<std::streamsize>(output.size()));
    out.close();
    if (!out) Fail(std::string("Cannot write ") + argv[2]);
  } catch (const std::exception& e) {
    std::cerr << argv[1] << ": " << e.what() << "\n";
    return 1;
  }
  return 0;
}
