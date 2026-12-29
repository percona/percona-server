/* Copyright (c) 2026, Percona and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is also distributed with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have included with MySQL.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#ifndef KEYRING_COMMON_JSON_PARSE_INCLUDED
#define KEYRING_COMMON_JSON_PARSE_INCLUDED

#include <cstddef>
#include <cstdint>

#include "my_rapidjson_size_t.h"

#include <rapidjson/document.h>
#include <rapidjson/reader.h>

namespace keyring_common {
namespace json_data {

/** Maximum nesting depth of arrays and objects in parsed JSON documents */
inline constexpr std::size_t max_json_depth = 100;

namespace detail {

/**
  SAX handler that builds a document and stops parsing when arrays and
  objects are nested deeper than the given limit
*/
class Depth_limited_handler {
 public:
  Depth_limited_handler(rapidjson::Document *document, std::size_t max_depth)
      : m_document(document), m_max_depth(max_depth) {}

  bool Null() { return m_document->Null(); }
  bool Bool(bool value) { return m_document->Bool(value); }
  bool Int(int value) { return m_document->Int(value); }
  bool Uint(unsigned value) { return m_document->Uint(value); }
  bool Int64(std::int64_t value) { return m_document->Int64(value); }
  bool Uint64(std::uint64_t value) { return m_document->Uint64(value); }
  bool Double(double value) { return m_document->Double(value); }
  bool RawNumber(const char *str, rapidjson::SizeType length, bool copy) {
    return m_document->RawNumber(str, length, copy);
  }
  bool String(const char *str, rapidjson::SizeType length, bool copy) {
    return m_document->String(str, length, copy);
  }
  bool Key(const char *str, rapidjson::SizeType length, bool copy) {
    return m_document->Key(str, length, copy);
  }
  bool StartObject() { return enter() && m_document->StartObject(); }
  bool EndObject(rapidjson::SizeType count) {
    --m_depth;
    return m_document->EndObject(count);
  }
  bool StartArray() { return enter() && m_document->StartArray(); }
  bool EndArray(rapidjson::SizeType count) {
    --m_depth;
    return m_document->EndArray(count);
  }

 private:
  bool enter() { return ++m_depth <= m_max_depth; }

  rapidjson::Document *m_document;
  std::size_t m_max_depth;
  std::size_t m_depth{0};
};

}  // namespace detail

/**
  Parse JSON text into a document

  The parser does not recurse, and it fails for documents in which arrays
  and objects are nested deeper than max_depth. Unlike
  rapidjson::Document::Parse(), it does not update the parse error of the
  document: use the return value.

  @param [in,out] document  The parsed document; unchanged if parsing fails
  @param [in]     json      Null-terminated JSON text
  @param [in]     max_depth Maximum nesting depth of arrays and objects

  @returns status of the parsing
    @retval false Success
    @retval true  The text is not valid JSON, or it is nested deeper than
                  max_depth
*/
inline bool parse_json(rapidjson::Document &document, const char *json,
                       std::size_t max_depth = max_json_depth) {
  bool failed = true;
  auto generator = [&failed, json, max_depth](rapidjson::Document &target) {
    detail::Depth_limited_handler handler(&target, max_depth);
    rapidjson::Reader reader;
    rapidjson::StringStream stream(json);
    failed =
        reader.Parse<rapidjson::kParseIterativeFlag>(stream, handler).IsError();
    return !failed;
  };
  document.Populate(generator);
  return failed;
}

}  // namespace json_data
}  // namespace keyring_common

#endif  // KEYRING_COMMON_JSON_PARSE_INCLUDED
