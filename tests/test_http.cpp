#include "heartbeat/http.hpp"

#include <gtest/gtest.h>

#include <string>

using namespace heartbeat::http;

namespace {

TEST(ParseRequestTest, SimpleGetRequest) {
  const std::string raw =
      "GET /healthz?verbose=1 HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
  const ParseResult result = parse_request(raw);
  ASSERT_EQ(result.status, ParseStatus::Complete);
  EXPECT_EQ(result.request.method, "GET");
  EXPECT_EQ(result.request.path, "/healthz");
  EXPECT_EQ(result.request.query, "verbose=1");
  EXPECT_EQ(result.request.version, "HTTP/1.1");
  EXPECT_EQ(result.request.headers.at("host"), "localhost");
  EXPECT_EQ(result.request.headers.at("connection"), "keep-alive");
  EXPECT_EQ(result.consumed, raw.size());
}

TEST(ParseRequestTest, IncompleteHeadersNeedMoreData) {
  const auto result = parse_request("GET /healthz HTTP/1.1\r\nHost: localhost\r\n");
  EXPECT_EQ(result.status, ParseStatus::Incomplete);
}

TEST(ParseRequestTest, BodyUsesContentLengthAndLeavesExtraData) {
  const std::string raw =
      "POST /api/x HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nhelloEXTRA";
  const ParseResult result = parse_request(raw);
  ASSERT_EQ(result.status, ParseStatus::Complete);
  EXPECT_EQ(result.request.body, "hello");
  EXPECT_EQ(result.consumed, raw.size() - 5);
}

TEST(ParseRequestTest, IncompleteBodyNeedsMoreData) {
  const auto partial = parse_request(
      "POST /api/x HTTP/1.1\r\nContent-Length: 5\r\n\r\nhe");
  EXPECT_EQ(partial.status, ParseStatus::Incomplete);
}

TEST(ParseRequestTest, RejectsMalformedRequests) {
  EXPECT_EQ(parse_request("GET nope HTTP/1.1\r\n\r\n").status, ParseStatus::Error);
  EXPECT_EQ(parse_request("G3T / HTTP/1.1\r\n\r\n").status, ParseStatus::Error);
  EXPECT_EQ(parse_request("GET / HTTP/2.0\r\n\r\n").status, ParseStatus::Error);
  EXPECT_EQ(parse_request("GET / HTTP/1.1\r\nbroken-header\r\n\r\n").status, ParseStatus::Error);
  EXPECT_EQ(parse_request("GET / HTTP/1.1\r\nContent-Length: xyz\r\n\r\n").status,
            ParseStatus::Error);
}

TEST(ParseRequestTest, RejectsTransferEncoding) {
  const auto result = parse_request(
      "POST /api/x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n");
  EXPECT_EQ(result.status, ParseStatus::Error);
}

TEST(ParseRequestTest, RejectsOversizedHeaderBlock) {
  std::string raw = "GET / HTTP/1.1\r\nX-Fill: ";
  raw.append(20000, 'a');
  EXPECT_EQ(parse_request(raw).status, ParseStatus::Error);
}

TEST(ParseRequestTest, SupportsHttp10) {
  const auto result = parse_request("GET / HTTP/1.0\r\n\r\n");
  ASSERT_EQ(result.status, ParseStatus::Complete);
  EXPECT_EQ(result.request.version, "HTTP/1.0");
}

TEST(QueryTest, DecodesAndSplitsPairs) {
  const auto query = parse_query("?id=a%2Db&comment=hello+world&&flag");
  EXPECT_EQ(query.at("id"), "a-b");
  EXPECT_EQ(query.at("comment"), "hello world");
  EXPECT_EQ(query.at("flag"), "");
}

TEST(QueryTest, UrlDecodeHandlesEscapesAndIncompletePercent) {
  EXPECT_EQ(url_decode("a%20b+c"), "a b c");
  EXPECT_EQ(url_decode("%E4%B8%AD"), "\xE4\xB8\xAD");
  EXPECT_EQ(url_decode("bad%2"), "bad%2");
}

TEST(ResponseTest, BuildsContentLengthAndConnectionHeaders) {
  Response response;
  response.status = 201;
  response.body = "{}";
  const std::string text = make_response(response, true);
  EXPECT_EQ(text.rfind("HTTP/1.1 201 Created\r\n", 0), 0u);
  EXPECT_NE(text.find("Content-Length: 2\r\n"), std::string::npos);
  EXPECT_NE(text.find("Connection: keep-alive\r\n"), std::string::npos);
  EXPECT_NE(text.find("\r\n\r\n{}"), std::string::npos);
  EXPECT_NE(make_response(response, false).find("Connection: close\r\n"), std::string::npos);
}

}  // namespace
