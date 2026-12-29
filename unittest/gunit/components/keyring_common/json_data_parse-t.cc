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

#include <cstddef>
#include <cstdint>
#include <string>

#include "components/keyrings/common/data/data.h"
#include "components/keyrings/common/data/meta.h"
#include "components/keyrings/common/json_data/json_ds.h"
#include "components/keyrings/common/json_data/json_parse.h"
#include "components/keyrings/common/json_data/json_reader.h"
#include "components/keyrings/common/json_data/json_writer.h"

#include <rapidjson/document.h>

#include <gtest/gtest.h>

namespace json_data_parse_unittest {

using keyring_common::data::Data;
using keyring_common::json_data::Json_data_extension;
using keyring_common::json_data::Json_reader;
using keyring_common::json_data::Json_writer;
using keyring_common::json_data::max_json_depth;
using keyring_common::json_data::parse_json;
using keyring_common::meta::Metadata;

class KeyringCommonJsonParse_test : public ::testing::Test {};

namespace {
/** Arrays nested depth levels deep */
std::string nested_arrays(std::size_t depth) {
  return std::string(depth, '[') + std::string(depth, ']');
}

/** Objects nested depth levels deep: {"a":{"a":...{}}} */
std::string nested_objects(std::size_t depth) {
  EXPECT_GT(depth, 0U);
  std::string json;
  for (std::size_t i = 1; i < depth; ++i) json += "{\"a\":";
  json += "{}";
  json += std::string(depth - 1, '}');
  return json;
}

/** Two million opening brackets */
std::string deep_input() {
  std::string json(2000000, '[');
  return json;
}

/** Keyring data with one element whose extension is nested depth levels */
std::string keyring_data(std::size_t extension_depth) {
  return R"({"version":"1.0","elements":[{"user":"u","data_id":"k",)"
         R"("data_type":"AES","data":"00","extension":)" +
         nested_arrays(extension_depth) + "}]}";
}

/** parse_json() gives the same document as rapidjson::Document::Parse() */
void expect_same_as_parse(const char *json) {
  rapidjson::Document expected;
  ASSERT_FALSE(expected.Parse(json).HasParseError()) << json;
  rapidjson::Document document;
  ASSERT_FALSE(parse_json(document, json)) << json;
  EXPECT_TRUE(document == expected) << json;
}
}  // namespace

TEST_F(KeyringCommonJsonParse_test, ParsesValues) {
  rapidjson::Document document;
  ASSERT_FALSE(parse_json(
      document,
      R"({"s":"text","i":-1,"u":1,"d":1.5,"b":true,"n":null,"a":[1,{}]})"));
  ASSERT_TRUE(document.IsObject());
  EXPECT_STREQ(document["s"].GetString(), "text");
  EXPECT_EQ(document["i"].GetInt(), -1);
  EXPECT_EQ(document["u"].GetUint(), 1U);
  EXPECT_EQ(document["d"].GetDouble(), 1.5);
  EXPECT_TRUE(document["b"].GetBool());
  EXPECT_TRUE(document["n"].IsNull());
  ASSERT_TRUE(document["a"].IsArray());
  EXPECT_EQ(document["a"].Size(), 2U);
  EXPECT_TRUE(document["a"][1].IsObject());
}

TEST_F(KeyringCommonJsonParse_test, ParsesLikeDocumentParse) {
  for (const char *json :
       {R"({"s":"text","i":-1,"u":1,"d":1.5,"b":true,"n":null,"a":[1,{}]})",
        R"([-9223372036854775808,9223372036854775807,18446744073709551615])",
        R"(["\"\\\/\b\f\n\r\t","\u00e9\u20ac\ud83d\ude00"])", "\"\"", "0", "[]",
        "{}"}) {
    expect_same_as_parse(json);
  }

  rapidjson::Document document;
  ASSERT_FALSE(parse_json(
      document, R"([-9223372036854775808,18446744073709551615,"a\u0000b"])"));
  EXPECT_EQ(document[0].GetInt64(), INT64_MIN);
  EXPECT_EQ(document[1].GetUint64(), UINT64_MAX);
  EXPECT_EQ(document[2].GetStringLength(), 3U);
  EXPECT_EQ(std::string(document[2].GetString(), 3), std::string("a\0b", 3));
}

TEST_F(KeyringCommonJsonParse_test, RejectsInvalidJson) {
  for (const char *json : {"", "[1,", "{} {}", "{\"a\"}", "nul"}) {
    rapidjson::Document document;
    EXPECT_TRUE(parse_json(document, json)) << json;
  }
}

TEST_F(KeyringCommonJsonParse_test, AcceptsDepthLimit) {
  rapidjson::Document document;
  EXPECT_FALSE(parse_json(document, nested_arrays(max_json_depth).c_str()));
  EXPECT_TRUE(document.IsArray());
  EXPECT_FALSE(parse_json(document, nested_objects(max_json_depth).c_str()));
  EXPECT_TRUE(document.IsObject());
}

TEST_F(KeyringCommonJsonParse_test, RejectsOverDepthLimit) {
  rapidjson::Document document;
  document.SetInt(1);
  EXPECT_TRUE(parse_json(document, nested_arrays(max_json_depth + 1).c_str()));
  EXPECT_TRUE(parse_json(document, nested_objects(max_json_depth + 1).c_str()));
  // The document is unchanged
  ASSERT_TRUE(document.IsInt());
  EXPECT_EQ(document.GetInt(), 1);
}

TEST_F(KeyringCommonJsonParse_test, CountsDepthNotSize) {
  // Siblings do not add to the depth
  const std::string inner = nested_arrays(max_json_depth - 1);
  const std::string json = "[" + inner + "," + inner + "," + inner + "]";
  rapidjson::Document document;
  EXPECT_FALSE(parse_json(document, json.c_str()));
  ASSERT_TRUE(document.IsArray());
  EXPECT_EQ(document.Size(), 3U);

  EXPECT_FALSE(parse_json(document, "[[1]]", 2));
  EXPECT_TRUE(parse_json(document, "[[1]]", 1));
}

TEST_F(KeyringCommonJsonParse_test, CountsMixedNesting) {
  const char *json = R"([{"a":[{"b":[]}],"c":{}}])";
  rapidjson::Document document;
  EXPECT_FALSE(parse_json(document, json, 5));
  EXPECT_TRUE(parse_json(document, json, 4));
}

TEST_F(KeyringCommonJsonParse_test, ZeroDepth) {
  rapidjson::Document document;
  EXPECT_FALSE(parse_json(document, "1", 0));
  EXPECT_EQ(document.GetInt(), 1);
  EXPECT_FALSE(parse_json(document, "\"text\"", 0));
  EXPECT_TRUE(document.IsString());
  EXPECT_TRUE(parse_json(document, "[]", 0));
  EXPECT_TRUE(parse_json(document, "{}", 0));
}

TEST_F(KeyringCommonJsonParse_test, RejectsDeepInput) {
  rapidjson::Document document;
  EXPECT_TRUE(parse_json(document, deep_input().c_str()));
}

TEST_F(KeyringCommonJsonParse_test, ReaderDepthLimit) {
  // The root object, "elements" and the element add three levels
  const Json_reader reader(keyring_data(max_json_depth - 3));
  EXPECT_TRUE(reader.valid());
  EXPECT_EQ(reader.num_elements(), 1U);

  const Json_reader over_limit_reader(keyring_data(max_json_depth - 2));
  EXPECT_FALSE(over_limit_reader.valid());

  const Json_reader deep_reader(deep_input());
  EXPECT_FALSE(deep_reader.valid());
}

TEST_F(KeyringCommonJsonParse_test, WriterDepthLimit) {
  Json_writer writer(keyring_data(max_json_depth - 3));
  EXPECT_TRUE(writer.valid());
  EXPECT_EQ(writer.num_elements(), 1U);

  Json_writer over_limit_writer(keyring_data(max_json_depth - 2));
  EXPECT_FALSE(over_limit_writer.valid());
  Json_data_extension extension;
  EXPECT_TRUE(over_limit_writer.add_element(Metadata("key1", "u"),
                                            Data("data", "AES"), extension));

  Json_writer deep_writer(deep_input());
  EXPECT_FALSE(deep_writer.valid());
}

TEST_F(KeyringCommonJsonParse_test, WriterSetDataDepthLimit) {
  Json_writer writer;
  ASSERT_TRUE(writer.valid());
  EXPECT_TRUE(writer.set_data(keyring_data(max_json_depth - 3)));
  EXPECT_EQ(writer.num_elements(), 1U);
  EXPECT_FALSE(writer.set_data(keyring_data(max_json_depth - 2)));
  EXPECT_FALSE(writer.valid());
  EXPECT_FALSE(writer.set_data(deep_input()));
}

}  // namespace json_data_parse_unittest
