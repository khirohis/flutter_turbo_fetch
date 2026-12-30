#include "curl_helpers.h"
#include "curl_transport.h"
#include "turbo_http_executor.h"

#include <curl/curl.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "test/loopback_http_server.h"
#include "test/test_assertions.h"

namespace flutter_turbo_fetch {
namespace test {

namespace {

TurboHttpRequest CreateRequest(
    const std::string& request_id = "test-req",
    const std::string& url = "https://example.com/api",
    const std::string& method = "GET",
    const std::unordered_map<std::string, std::string>& headers = {},
    const std::vector<uint8_t>* body = nullptr,
    std::optional<int64_t> max_response_bytes = std::nullopt,
    bool follow_redirects = true,
    bool allow_bad_certificates = false) {
  const int64_t timeout_ms = 5000;
  return TurboHttpRequest(
      request_id, url, method, headers, body, &timeout_ms, &timeout_ms,
      &timeout_ms, follow_redirects, allow_bad_certificates,
      max_response_bytes.has_value() ? &(*max_response_bytes) : nullptr);
}

TurboHttpResponse ExecuteSync(TurboHttpExecutor& executor,
                              const TurboHttpRequest& request) {
  std::mutex mtx;
  std::condition_variable cv;
  std::optional<TurboHttpResponse> result_opt;
  std::atomic<int> call_count{0};

  executor.Execute(request, [&](TurboHttpResponse response) {
    call_count.fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(mtx);
      result_opt = std::move(response);
      cv.notify_one();
    }
  });

  std::unique_lock<std::mutex> lock(mtx);
  bool finished = cv.wait_for(lock, std::chrono::seconds(5),
                              [&] { return result_opt.has_value(); });
  ASSERT_TRUE(finished);
  ASSERT_EQ(1, call_count.load());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
  ASSERT_FALSE(executor.has_active_request(request.request_id()));
  return std::move(*result_opt);
}

TurboHttpResponse MakeOkResponse(int64_t status = 200,
                                 std::string message = "OK",
                                 std::vector<uint8_t> body = {}) {
  return TurboHttpResponse(status, std::move(message), {}, std::move(body));
}

}  // namespace

// =============================================================================
// 1. CurlHelpers: Error Classification
// =============================================================================

TURBO_TEST(CurlHelpers_ClassifyCurlError_ClassifiesCanceledRequest) {
  auto [code1, msg1] = ClassifyCurlError(
      CURLE_ABORTED_BY_CALLBACK, true, ExecutionPhase::kReceiving, nullptr);
  ASSERT_EQ(std::string(TurboErrorCodes::kCancel), code1);

  // Even with CURLE_OK, is_canceled == true must classify as cancel.
  auto [code2, msg2] = ClassifyCurlError(
      CURLE_OK, true, ExecutionPhase::kReceiving, nullptr);
  ASSERT_EQ(std::string(TurboErrorCodes::kCancel), code2);

  // CURLE_ABORTED_BY_CALLBACK without timeout also classifies as cancel.
  auto [code3, msg3] = ClassifyCurlError(
      CURLE_ABORTED_BY_CALLBACK, false, ExecutionPhase::kConnecting, nullptr);
  ASSERT_EQ(std::string(TurboErrorCodes::kCancel), code3);
}

TURBO_TEST(CurlHelpers_ClassifyCurlError_ClassifiesTimeoutsCorrectly) {
  // Pre-set timed_out_error_code takes priority over cancel/CURLE_ABORTED_BY_CALLBACK.
  auto [code_pre, msg_pre] = ClassifyCurlError(
      CURLE_ABORTED_BY_CALLBACK, true, ExecutionPhase::kReceiving,
      TurboErrorCodes::kReceiveTimeout);
  ASSERT_EQ(std::string(TurboErrorCodes::kReceiveTimeout), code_pre);

  auto [code_conn, msg_conn] = ClassifyCurlError(
      CURLE_OPERATION_TIMEDOUT, false, ExecutionPhase::kConnecting, nullptr);
  ASSERT_EQ(std::string(TurboErrorCodes::kConnectionTimeout), code_conn);

  auto [code_send, msg_send] = ClassifyCurlError(
      CURLE_OPERATION_TIMEDOUT, false, ExecutionPhase::kSendingBody, nullptr);
  ASSERT_EQ(std::string(TurboErrorCodes::kSendTimeout), code_send);

  auto [code_recv, msg_recv] = ClassifyCurlError(
      CURLE_OPERATION_TIMEDOUT, false, ExecutionPhase::kReceiving, nullptr);
  ASSERT_EQ(std::string(TurboErrorCodes::kReceiveTimeout), code_recv);
}

TURBO_TEST(CurlHelpers_ClassifyCurlError_ClassifiesCertificateAndConnectionErrors) {
  // SSL / certificate errors
  const CURLcode cert_codes[] = {
      CURLE_PEER_FAILED_VERIFICATION,
      CURLE_SSL_CONNECT_ERROR,
      CURLE_SSL_CERTPROBLEM,
      CURLE_SSL_CIPHER,
      CURLE_SSL_CACERT_BADFILE,
      CURLE_SSL_SHUTDOWN_FAILED,
      CURLE_SSL_CRL_BADFILE,
      CURLE_SSL_ISSUER_ERROR,
      CURLE_SSL_PINNEDPUBKEYNOTMATCH,
      CURLE_SSL_INVALIDCERTSTATUS,
#if LIBCURL_VERSION_NUM >= 0x074D00
      CURLE_SSL_CLIENTCERT,
#endif
  };
  for (CURLcode c : cert_codes) {
    auto [code, msg] =
        ClassifyCurlError(c, false, ExecutionPhase::kConnecting, nullptr);
    ASSERT_EQ(std::string(TurboErrorCodes::kBadCertificate), code);
  }

  // Connection / protocol / proxy / URL / redirect errors
  const CURLcode conn_codes[] = {
      CURLE_COULDNT_RESOLVE_HOST,
      CURLE_COULDNT_RESOLVE_PROXY,
      CURLE_COULDNT_CONNECT,
#if LIBCURL_VERSION_NUM >= 0x074900
      CURLE_PROXY,
#endif
#if LIBCURL_VERSION_NUM >= 0x074500
      CURLE_QUIC_CONNECT_ERROR,
#endif
      CURLE_GOT_NOTHING,
      CURLE_RECV_ERROR,
      CURLE_SEND_ERROR,
      CURLE_PARTIAL_FILE,
      CURLE_WEIRD_SERVER_REPLY,
      CURLE_BAD_CONTENT_ENCODING,
      CURLE_SEND_FAIL_REWIND,
      CURLE_INTERFACE_FAILED,
      CURLE_HTTP2,
      CURLE_HTTP2_STREAM,
      CURLE_UNSUPPORTED_PROTOCOL,
      CURLE_TOO_MANY_REDIRECTS,
      CURLE_URL_MALFORMAT,
  };
  for (CURLcode c : conn_codes) {
    auto [code, msg] =
        ClassifyCurlError(c, false, ExecutionPhase::kConnecting, nullptr);
    ASSERT_EQ(std::string(TurboErrorCodes::kConnectionError), code);
  }

  // Unclassified error -> unknown
  auto [code_unk, msg_unk] = ClassifyCurlError(
      CURLE_FAILED_INIT, false, ExecutionPhase::kConnecting, nullptr);
  ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), code_unk);
}

// =============================================================================
// 2. CurlHelpers: Request Validation & Normalization
// =============================================================================

TURBO_TEST(CurlHelpers_ValidateCurlRequest_NormalizesValidRequest) {
  const std::vector<uint8_t> payload = {'h', 'i'};
  const std::unordered_map<std::string, std::string> headers = {
      {"X-Token", "abc123"},
      {"Accept-Encoding", "identity"},
      {"Expect", "100-continue"},
  };
  const int64_t connect_ms = 1000;
  const int64_t send_ms = 2000;
  const int64_t recv_ms = 3000;
  const int64_t max_bytes = 4096;

  TurboHttpRequest request("req-valid", "HTTPS://example.com:8443/v1?k=v",
                           "POST", headers, &payload, &connect_ms, &recv_ms,
                           &send_ms, false, true, &max_bytes);

  ValidatedCurlRequest validated;
  std::string error_message;
  ASSERT_TRUE(ValidateCurlRequest(request, &validated, &error_message));
  ASSERT_EQ(std::string("req-valid"), validated.request_id);
  ASSERT_EQ(std::string("HTTPS://example.com:8443/v1?k=v"), validated.url);
  ASSERT_EQ(std::string("POST"), validated.method);
  ASSERT_EQ(static_cast<size_t>(3), validated.headers.size());
  ASSERT_TRUE(validated.has_accept_encoding_header);
  ASSERT_TRUE(validated.has_expect_header);
  ASSERT_TRUE(validated.body.has_value());
  ASSERT_EQ(payload, *validated.body);
  ASSERT_TRUE(validated.connect_timeout_ms.has_value());
  ASSERT_EQ(static_cast<int64_t>(1000), *validated.connect_timeout_ms);
  ASSERT_TRUE(validated.send_timeout_ms.has_value());
  ASSERT_EQ(static_cast<int64_t>(2000), *validated.send_timeout_ms);
  ASSERT_TRUE(validated.receive_timeout_ms.has_value());
  ASSERT_EQ(static_cast<int64_t>(3000), *validated.receive_timeout_ms);
  ASSERT_TRUE(validated.max_response_bytes.has_value());
  ASSERT_EQ(static_cast<int64_t>(4096), *validated.max_response_bytes);
  ASSERT_FALSE(validated.follow_redirects);
  ASSERT_TRUE(validated.allow_bad_certificates);
}

TURBO_TEST(CurlHelpers_ValidateCurlRequest_NormalizesMaxResponseBytesAndTimeouts) {
  // Negative maxResponseBytes is clamped to 0, and 0 is preserved (not treated as unlimited).
  {
    ValidatedCurlRequest validated;
    std::string error_message;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("req-neg-max", "https://example.com/", "GET", {}, nullptr, -10),
        &validated, &error_message));
    ASSERT_TRUE(validated.max_response_bytes.has_value());
    ASSERT_EQ(static_cast<int64_t>(0), *validated.max_response_bytes);
  }
  {
    ValidatedCurlRequest validated;
    std::string error_message;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("req-zero-max", "https://example.com/", "GET", {}, nullptr, 0),
        &validated, &error_message));
    ASSERT_TRUE(validated.max_response_bytes.has_value());
    ASSERT_EQ(static_cast<int64_t>(0), *validated.max_response_bytes);
  }

  // ClampCurlTimeoutMs boundary values (clamped to overflow-safe INT_MAX)
  ASSERT_EQ(0L, ClampCurlTimeoutMs(-100));
  ASSERT_EQ(0L, ClampCurlTimeoutMs(0));
  ASSERT_EQ(1500L, ClampCurlTimeoutMs(1500));
  ASSERT_EQ(static_cast<long>(INT_MAX),
            ClampCurlTimeoutMs(std::numeric_limits<int64_t>::max()));
}

TURBO_TEST(CurlHelpers_ValidateCurlRequest_RejectsInvalidMethodUrlAndHeaders) {
  ValidatedCurlRequest validated;
  std::string error_message;

  // Invalid HTTP methods
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("m1", "https://example.com/", ""), &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("m2", "https://example.com/", "GET /"), &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("m3", "https://example.com/", "GET\r\nX"), &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("m4", "https://example.com/", "G\xC3\xA9T"), &validated, &error_message));

  // Valid custom RFC token method
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("m5", "https://example.com/", "M-SEARCH"), &validated, &error_message));
  ASSERT_EQ(std::string("M-SEARCH"), validated.method);

  // Invalid URLs (empty, unsupported scheme, missing host, control chars / NUL)
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("u1", ""), &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("u2", "ftp://example.com/file"), &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("u3", "https://"), &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("u4", "http:///only-path"), &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("u5", "https://example.com/a\r\nb"), &validated, &error_message));
  const std::string nul_url("https://example.com/a\0b", 23);
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("u6", nul_url), &validated, &error_message));

  // Invalid header names (empty, whitespace, colon, CRLF, non-ASCII)
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("h1", "https://example.com/", "GET", {{"", "v"}}),
      &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("h2", "https://example.com/", "GET", {{"Bad Header", "v"}}),
      &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("h3", "https://example.com/", "GET", {{"Bad:Header", "v"}}),
      &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("h4", "https://example.com/", "GET", {{"Bad\r\nHeader", "v"}}),
      &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("h5", "https://example.com/", "GET", {{"X-\xC3\xA9", "v"}}),
      &validated, &error_message));

  // Invalid header values (CR, LF, NUL, C0 controls, DEL, non-ASCII)
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("hv1", "https://example.com/", "GET", {{"X-Val", "a\r\nb"}}),
      &validated, &error_message));
  const std::string nul_val("a\0b", 3);
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("hv2", "https://example.com/", "GET", {{"X-Val", nul_val}}),
      &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("hv3", "https://example.com/", "GET",
                    {{"X-Label", "caf\xC3\xA9\r\nInjected: 1"}}),
      &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("hv4", "https://example.com/", "GET",
                    {{"X-Label", "caf\xC3\xA9"}}),
      &validated, &error_message));

  // Valid printable ASCII + HTAB + empty header values & non-ASCII URL path
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("hv-ok",
                    "https://example.com/search?q=\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88",
                    "GET",
                    {{"X-Tab", "a\tb"}, {"X-Empty", ""}}),
      &validated, &error_message));
  ASSERT_FALSE(validated.has_accept_encoding_header);
  ASSERT_FALSE(validated.has_expect_header);
}

TURBO_TEST(CurlHelpers_ValidateCurlRequest_CommonPreValidationVectors) {
  ValidatedCurlRequest validated;
  std::string error_message;

  // Empty requestId rejected.
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("", "https://example.com/", "GET"),
      &validated, &error_message));

  // Strict RFC 9110 tchar HTTP methods (no leading/trailing whitespace trim).
  const std::vector<std::string> invalid_methods = {
      "", " GET", "GET ", "G T", "GET\r\n", "G:T", "G(T)", "G\xC3\x89",
  };
  for (const auto& m : invalid_methods) {
    ASSERT_FALSE(ValidateCurlRequest(
        CreateRequest("mv", "https://example.com/", m),
        &validated, &error_message));
  }

  // Valid methods are normalized to ASCII uppercase.
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("mv-get", "https://example.com/", "get"),
      &validated, &error_message));
  ASSERT_EQ(std::string("GET"), validated.method);

  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("mv-custom", "https://example.com/", "custom-method_1"),
      &validated, &error_message));
  ASSERT_EQ(std::string("CUSTOM-METHOD_1"), validated.method);

  // Unsupported URL schemes (no implicit ws/wss conversion).
  const std::vector<std::string> invalid_schemes = {
      "",
      "ftp://example.com",
      "file:///etc/passwd",
      "ws://example.com",
      "wss://example.com",
  };
  for (const auto& u : invalid_schemes) {
    ASSERT_FALSE(ValidateCurlRequest(
        CreateRequest("us", u, "GET"), &validated, &error_message));
  }

  // Invalid URL structure, host, IPv4 alternatives, IPv6, ports, whitespace.
  const std::vector<std::string> invalid_urls = {
      "https://",
      "https:///path",
      "https://example.com:/",
      "https://example.com:0/",
      "https://example.com:65536/",
      "https://999.999.999.999/",
      "https://127.1/",
      "https://0177.0.0.1/",
      "https://0x7f.0.0.1/",
      "https://2130706433/",
      "https://[not-ipv6]/",
      "https://[::1::2]/",
      "https://ex ample.com/",
      "https://example.com/a b",
      "https://example.com/#a b",
      "https://example.com/\r\n",
      "https://a..b/",
      "https://ex[a]mple.com/",
  };
  for (const auto& u : invalid_urls) {
    ASSERT_FALSE(ValidateCurlRequest(
        CreateRequest("uu", u, "GET"), &validated, &error_message));
  }

  // Valid canonical IPv4 and IPv6 literals.
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("ok-v4", "http://127.0.0.1:8080/ok", "GET"),
      &validated, &error_message));
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("ok-v6", "http://[2001:db8::1]/ok", "GET"),
      &validated, &error_message));
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("ok-v6v4", "http://[::ffff:127.0.0.1]:8080/ok", "GET"),
      &validated, &error_message));

  // URL userinfo (@) rejected without leaking credentials into error_message.
  error_message.clear();
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("ui1", "https://alice:s3cr3t@example.com/private", "GET"),
      &validated, &error_message));
  ASSERT_TRUE(error_message.find("alice") == std::string::npos);
  ASSERT_TRUE(error_message.find("s3cr3t") == std::string::npos);

  error_message.clear();
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("ui2", "https://bob@example.com/", "GET"),
      &validated, &error_message));
  ASSERT_TRUE(error_message.find("bob") == std::string::npos);

  // URL #fragment stripped before transmission while preserving metadata.
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("frag", "https://example.com/a?b=1#sec", "GET"),
      &validated, &error_message));
  ASSERT_EQ(std::string("https://example.com/a?b=1"), validated.url);
  ASSERT_EQ(std::string("example.com"),
            validated.url.substr(validated.url_meta.host_offset,
                                 validated.url_meta.host_length));
  ASSERT_EQ(std::string("/a?b=1"),
            validated.url.substr(validated.url_meta.path_and_query_offset,
                                 validated.url_meta.path_and_query_length));

  // Strict RFC 9110 tchar header names.
  const std::vector<std::string> invalid_header_names = {
      "", "X Foo", "X:Foo", ":path", "X(Foo)", "X/Foo", "X@Foo", "X=Foo",
      "X\r\n", "X-\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E",
  };
  for (const auto& name : invalid_header_names) {
    ASSERT_FALSE(ValidateCurlRequest(
        CreateRequest("hn", "https://example.com/", "GET", {{name, "ok"}}),
        &validated, &error_message));
  }

  // Strict printable ASCII + HTAB header values.
  const std::vector<std::string> invalid_header_values = {
      "a\r\nb",
      "a\nb",
      std::string("a\0b", 3),
      std::string("a\x01" "b", 3),
      std::string("a\x7f" "b", 3),
      "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E",
  };
  for (const auto& val : invalid_header_values) {
    ASSERT_FALSE(ValidateCurlRequest(
        CreateRequest("hv", "https://example.com/", "GET", {{"X-Test", val}}),
        &validated, &error_message));
  }

  // GET / HEAD with non-empty body rejected; null or empty body allowed.
  const std::vector<uint8_t> non_empty_body = {0x01};
  const std::vector<uint8_t> empty_body = {};
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("gb1", "https://example.com/", "GET", {}, &non_empty_body),
      &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("gb2", "https://example.com/", "get", {}, &non_empty_body),
      &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("hb1", "https://example.com/", "HEAD", {}, &non_empty_body),
      &validated, &error_message));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("hb2", "https://example.com/", "head", {}, &non_empty_body),
      &validated, &error_message));

  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("gb-null", "https://example.com/", "GET", {}, nullptr),
      &validated, &error_message));
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("gb-empty", "https://example.com/", "GET", {}, &empty_body),
      &validated, &error_message));
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("hb-null", "https://example.com/", "HEAD", {}, nullptr),
      &validated, &error_message));
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("hb-empty", "https://example.com/", "HEAD", {}, &empty_body),
      &validated, &error_message));
}

// =============================================================================
// 3. CurlHelpers: Status Line, Content-Length & Raw Header Parsing
// =============================================================================

TURBO_TEST(CurlHelpers_ParseStatusLine_ExtractsCodeAndMessage) {
  ParsedStatusLine status;

  ASSERT_TRUE(ParseStatusLine("HTTP/1.1 200 OK\r\n", &status));
  ASSERT_EQ(200, status.status_code);
  ASSERT_EQ(std::string("OK"), status.status_message);

  ASSERT_TRUE(ParseStatusLine("HTTP/1.1 404 Not Found\r\n", &status));
  ASSERT_EQ(404, status.status_code);
  ASSERT_EQ(std::string("Not Found"), status.status_message);

  ASSERT_TRUE(ParseStatusLine("HTTP/1.0 200 OK\r\n", &status));
  ASSERT_EQ(200, status.status_code);
  ASSERT_EQ(std::string("OK"), status.status_message);

  ASSERT_TRUE(ParseStatusLine("HTTP/2 204\r\n", &status));
  ASSERT_EQ(204, status.status_code);
  ASSERT_EQ(std::string(""), status.status_message);

  ASSERT_TRUE(ParseStatusLine("HTTP/3 200\r\n", &status));
  ASSERT_EQ(200, status.status_code);

  ASSERT_FALSE(ParseStatusLine("Content-Type: text/plain\r\n", &status));
  ASSERT_FALSE(ParseStatusLine("HTTP/1.1 not-a-code\r\n", &status));
  // Strict HTTP/<major>[.<minor>] version and single SP before 3-digit 100..599.
  ASSERT_FALSE(ParseStatusLine("HTTP/foo: 200\r\n", &status));
  ASSERT_FALSE(ParseStatusLine("HTTP/ 200 OK\r\n", &status));
  ASSERT_FALSE(ParseStatusLine("HTTP/1.1.1 200 OK\r\n", &status));
  ASSERT_FALSE(ParseStatusLine("HTTP/1.a 200 OK\r\n", &status));
  ASSERT_FALSE(ParseStatusLine("HTTP/1. 200 OK\r\n", &status));
  ASSERT_FALSE(ParseStatusLine("HTTP/.1 200 OK\r\n", &status));
  ASSERT_FALSE(ParseStatusLine("HTTP/1.1  200 OK\r\n", &status));
  ASSERT_FALSE(ParseStatusLine("HTTP/1.1 99 Low\r\n", &status));
  ASSERT_FALSE(ParseStatusLine("HTTP/1.1 600 High\r\n", &status));
}

TURBO_TEST(CurlHelpers_ParseContentLength_EnforcesStrictNonNegativeInteger) {
  auto zero = ParseContentLength("  0  ");
  ASSERT_TRUE(zero.has_value());
  ASSERT_EQ(static_cast<int64_t>(0), *zero);

  auto valid = ParseContentLength("1048576");
  ASSERT_TRUE(valid.has_value());
  ASSERT_EQ(static_cast<int64_t>(1048576), *valid);

  // Trailing garbage, negative, empty, or overflow must be rejected.
  ASSERT_FALSE(ParseContentLength("123abc").has_value());
  ASSERT_FALSE(ParseContentLength("-5").has_value());
  ASSERT_FALSE(ParseContentLength("").has_value());
  ASSERT_FALSE(ParseContentLength("   ").has_value());
  ASSERT_FALSE(ParseContentLength("999999999999999999999999").has_value());
}

TURBO_TEST(CurlRequestContext_OnHeaderLine_NormalizesAggregatesAndDropsRedirectHeaders) {
  const auto t0 = std::chrono::steady_clock::now();
  ValidatedCurlRequest validated;
  std::string err;
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("hdr-norm", "https://example.com/", "GET", {}, nullptr,
                    /*max_response_bytes=*/std::nullopt,
                    /*follow_redirects=*/true),
      &validated, &err));

  CurlRequestContext ctx;
  ctx.InitializeFromRequest(validated, t0);

  const std::string_view lines[] = {
      "HTTP/1.1 302 Found\r\n",
      "Location: https://example.com/final\r\n",
      "Set-Cookie: redirect_only=1\r\n",
      "Content-Length: 99999\r\n",
      "\r\n",
      "HTTP/2 200\r\n",
      "  Content-Type : application/json; charset=utf-8  \r\n",
      "Set-Cookie: session=abc; Path=/\r\n",
      "set-cookie: token=xyz; Secure\r\n",
      "X-Empty:   \r\n",
      "Malformed line without colon\r\n",
      ": leading colon\r\n",
      "Content-Length: 42\r\n",
      "X-Final: tail-without-crlf",
  };
  for (std::string_view line : lines) {
    ASSERT_TRUE(ctx.OnHeaderLine(line, t0));
  }

  // Final status message comes from HTTP/2 200 (empty), not 302 Found.
  ASSERT_EQ(std::string(""), ctx.status_message);

  // Redirect headers must be discarded.
  ASSERT_TRUE(ctx.response_headers.find("location") ==
              ctx.response_headers.end());

  // Final Content-Length overrides redirect Content-Length.
  ASSERT_TRUE(ctx.content_length.has_value());
  ASSERT_EQ(static_cast<int64_t>(42), *ctx.content_length);

  // Lowercase keys & multi-value aggregation
  ASSERT_EQ(std::string("application/json; charset=utf-8"),
            ctx.response_headers["content-type"][0]);
  ASSERT_EQ(static_cast<size_t>(2), ctx.response_headers["set-cookie"].size());
  ASSERT_EQ(std::string("session=abc; Path=/"),
            ctx.response_headers["set-cookie"][0]);
  ASSERT_EQ(std::string("token=xyz; Secure"),
            ctx.response_headers["set-cookie"][1]);
  ASSERT_EQ(std::string(""), ctx.response_headers["x-empty"][0]);
  ASSERT_EQ(std::string("tail-without-crlf"),
            ctx.response_headers["x-final"][0]);
}

// =============================================================================
// 4. CurlRequestContext: Redirect Reset, MaxBytes, Phase Timeout & Final Response
// =============================================================================

TURBO_TEST(CurlRequestContext_RedirectResetsHeadersAndSkipsIntermediateContentLengthLimit) {
  ValidatedCurlRequest validated;
  std::string err;
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("req-redir", "https://example.com/start", "GET", {}, nullptr,
                    /*max_response_bytes=*/64, /*follow_redirects=*/true),
      &validated, &err));

  const auto t0 = std::chrono::steady_clock::now();
  CurlRequestContext ctx;
  ctx.InitializeFromRequest(validated, t0);

  // Intermediate 302 with Content-Length larger than max_response_bytes must NOT abort.
  ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 302 Found\r\n", t0));
  ASSERT_TRUE(ctx.OnHeaderLine("Location: https://example.com/final\r\n", t0));
  ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 4096\r\n", t0));
  ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
  ASSERT_FALSE(ctx.is_exceeded_limit.load());

  // Final 200 response resets headers and status_message.
  ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
  ASSERT_TRUE(ctx.OnHeaderLine("X-Final: yes\r\n", t0));
  ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 5\r\n", t0));
  ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));

  const std::vector<uint8_t> body = {'h', 'e', 'l', 'l', 'o'};
  ASSERT_TRUE(ctx.OnBodyChunk(body.data(), body.size(), t0));

  TurboHttpResponse res =
      CurlMultiTransport::BuildFinalResponse(200, CURLE_OK, ctx);
  ASSERT_TRUE(res.error_code() == nullptr);
  ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
  ASSERT_EQ(std::string("OK"), *res.status_message());
  ASSERT_TRUE(res.headers().find("location") == res.headers().end());
  ASSERT_EQ(std::string("yes"), res.headers().at("x-final")[0]);
  ASSERT_EQ(body, *res.body());
}

TURBO_TEST(CurlRequestContext_HeadRequest_DoesNotAbortOnContentLengthExceedingLimit) {
  ValidatedCurlRequest validated;
  std::string err;
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("req-head", "https://example.com/file", "HEAD", {}, nullptr,
                    /*max_response_bytes=*/64),
      &validated, &err));

  const auto t0 = std::chrono::steady_clock::now();
  CurlRequestContext ctx;
  ctx.InitializeFromRequest(validated, t0);

  // HEAD response has no body; Content-Length advertises resource size only.
  ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
  ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 100000\r\n", t0));
  ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
  ASSERT_FALSE(ctx.is_exceeded_limit.load());

  TurboHttpResponse res =
      CurlMultiTransport::BuildFinalResponse(200, CURLE_OK, ctx);
  ASSERT_TRUE(res.error_code() == nullptr);
  ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
  ASSERT_TRUE(res.body()->empty());
}

TURBO_TEST(CurlRequestContext_MaxResponseBytes_TwoStageAndZeroBoundary) {
  const auto t0 = std::chrono::steady_clock::now();

  // 1. Content-Length header exceeds limit -> immediate abort at header end
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("m1", "https://example.com/", "GET", {}, nullptr, 64),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);

    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 65\r\n", t0));
    ASSERT_FALSE(ctx.OnHeaderLine("\r\n", t0));
    ASSERT_TRUE(ctx.is_exceeded_limit.load());

    TurboHttpResponse res = CurlMultiTransport::BuildFinalResponse(
        200, CURLE_WRITE_ERROR, ctx);
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kMaxResponseBytesExceeded),
              *res.error_code());
    ASSERT_NE(nullptr, res.error_message());
    ASSERT_TRUE(res.error_message()->find("64") != std::string::npos);
    ASSERT_TRUE(res.error_message()->find("65") != std::string::npos);
  }

  // 2. Exact boundary succeeds
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("m2", "https://example.com/", "GET", {}, nullptr, 64),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);

    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 64\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
    ASSERT_TRUE(ctx.response_body.capacity() >= 64);

    const std::vector<uint8_t> data(64, 0xAA);
    ASSERT_TRUE(ctx.OnBodyChunk(data.data(), 32, t0));
    ASSERT_TRUE(ctx.OnBodyChunk(data.data() + 32, 32, t0));

    TurboHttpResponse res =
        CurlMultiTransport::BuildFinalResponse(200, CURLE_OK, ctx);
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(data, *res.body());
  }

  // 3. Exceeding by 1 byte in chunked stream aborts, clears partial body,
  //    and reports both limit and observed byte count.
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("m3", "https://example.com/", "GET", {}, nullptr, 64),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);

    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
    const std::vector<uint8_t> chunk1(64, 0xBB);
    const uint8_t extra = 0xCC;
    ASSERT_TRUE(ctx.OnBodyChunk(chunk1.data(), chunk1.size(), t0));
    ASSERT_FALSE(ctx.OnBodyChunk(&extra, 1, t0));
    ASSERT_TRUE(ctx.is_exceeded_limit.load());
    ASSERT_TRUE(ctx.response_body.empty());

    TurboHttpResponse res = CurlMultiTransport::BuildFinalResponse(
        200, CURLE_WRITE_ERROR, ctx);
    ASSERT_EQ(std::string(TurboErrorCodes::kMaxResponseBytesExceeded),
              *res.error_code());
    ASSERT_NE(nullptr, res.error_message());
    ASSERT_TRUE(res.error_message()->find("64") != std::string::npos);
    ASSERT_TRUE(res.error_message()->find("65") != std::string::npos);
  }

  // 4. maxResponseBytes == 0: empty body succeeds, 1-byte body fails
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("m4", "https://example.com/", "GET", {}, nullptr, 0),
        &validated, &err));

    CurlRequestContext ctx_empty;
    ctx_empty.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx_empty.OnHeaderLine("HTTP/2 204\r\n", t0));
    ASSERT_TRUE(ctx_empty.OnHeaderLine("Content-Length: 0\r\n", t0));
    ASSERT_TRUE(ctx_empty.OnHeaderLine("\r\n", t0));
    TurboHttpResponse res_empty =
        CurlMultiTransport::BuildFinalResponse(204, CURLE_OK, ctx_empty);
    ASSERT_TRUE(res_empty.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(204), *res_empty.status_code());
    ASSERT_TRUE(res_empty.body()->empty());

    CurlRequestContext ctx_one;
    ctx_one.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx_one.OnHeaderLine("HTTP/2 200\r\n", t0));
    ASSERT_TRUE(ctx_one.OnHeaderLine("\r\n", t0));
    const uint8_t b = 0x01;
    ASSERT_FALSE(ctx_one.OnBodyChunk(&b, 1, t0));
    ASSERT_TRUE(ctx_one.is_exceeded_limit.load());
    TurboHttpResponse res_one = CurlMultiTransport::BuildFinalResponse(
        200, CURLE_WRITE_ERROR, ctx_one);
    ASSERT_EQ(std::string(TurboErrorCodes::kMaxResponseBytesExceeded),
              *res_one.error_code());
    ASSERT_TRUE(res_one.error_message()->find("0") != std::string::npos);
    ASSERT_TRUE(res_one.error_message()->find("1") != std::string::npos);
  }

  // 5. INT64_MAX boundary must not overflow
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("m5", "https://example.com/", "GET", {}, nullptr,
                      std::numeric_limits<int64_t>::max()),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
    const std::vector<uint8_t> data(32, 0x55);
    ASSERT_TRUE(ctx.OnBodyChunk(data.data(), data.size(), t0));
    ASSERT_FALSE(ctx.is_exceeded_limit.load());
  }
}

TURBO_TEST(
    CurlRequestContext_MaxResponseBytes_ExclusionsDuplicatesTrailersAndBoundedReserve) {
  const auto t0 = std::chrono::steady_clock::now();

  // 1. Excluded status codes (1xx, 204, 304, 401, 407) skip Stage 1 pre-check.
  const std::vector<std::string> excluded_status_lines = {
      "HTTP/1.1 100 Continue\r\n",
      "HTTP/1.1 103 Early Hints\r\n",
      "HTTP/1.1 204 No Content\r\n",
      "HTTP/1.1 304 Not Modified\r\n",
      "HTTP/1.1 401 Unauthorized\r\n",
      "HTTP/1.1 407 Proxy Authentication Required\r\n",
  };
  for (const auto& status_line : excluded_status_lines) {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("excl", "https://example.com/", "GET", {}, nullptr, 16),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx.OnHeaderLine(status_line, t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 99999\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
    ASSERT_FALSE(ctx.is_exceeded_limit.load());
  }

  // 1b. Intermediate 1xx / 401 / 407 with oversized Content-Length followed by
  //     a within-limit final 200 succeeds cleanly (native-layer.md §3.2).
  for (const std::string& interim_status :
       {std::string("HTTP/1.1 103 Early Hints\r\n"),
        std::string("HTTP/1.1 401 Unauthorized\r\n"),
        std::string("HTTP/1.1 407 Proxy Authentication Required\r\n")}) {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("interim-ok", "https://example.com/", "GET", {}, nullptr,
                      16),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx.OnHeaderLine(interim_status, t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 99999\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
    ASSERT_FALSE(ctx.is_exceeded_limit.load());

    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 2\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
    const std::vector<uint8_t> ok_body = {'o', 'k'};
    ASSERT_TRUE(ctx.OnBodyChunk(ok_body.data(), ok_body.size(), t0));
    TurboHttpResponse res =
        CurlMultiTransport::BuildFinalResponse(200, CURLE_OK, ctx);
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(ok_body, *res.body());
  }

  // 1c. Negative maxResponseBytes (-1) end-to-end boundary: empty body passes,
  //     1-byte body fails with maxResponseBytesExceeded (native-layer.md §3.2).
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("neg-max-e2e", "https://example.com/", "GET", {}, nullptr,
                      -1),
        &validated, &err));

    CurlRequestContext ctx_empty;
    ctx_empty.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx_empty.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx_empty.OnHeaderLine("Content-Length: 0\r\n", t0));
    ASSERT_TRUE(ctx_empty.OnHeaderLine("\r\n", t0));
    TurboHttpResponse res_empty =
        CurlMultiTransport::BuildFinalResponse(200, CURLE_OK, ctx_empty);
    ASSERT_TRUE(res_empty.error_code() == nullptr);
    ASSERT_TRUE(res_empty.body()->empty());

    CurlRequestContext ctx_one;
    ctx_one.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx_one.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx_one.OnHeaderLine("\r\n", t0));
    const uint8_t b = 0x42;
    ASSERT_FALSE(ctx_one.OnBodyChunk(&b, 1, t0));
    ASSERT_TRUE(ctx_one.is_exceeded_limit.load());
    TurboHttpResponse res_one = CurlMultiTransport::BuildFinalResponse(
        200, CURLE_WRITE_ERROR, ctx_one);
    ASSERT_EQ(std::string(TurboErrorCodes::kMaxResponseBytesExceeded),
              *res_one.error_code());
  }

  // 2. Final 401 with actual body > maxResponseBytes is still blocked in Stage 2.
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("401-body", "https://example.com/", "GET", {}, nullptr, 4),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 401 Unauthorized\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 8\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
    ASSERT_FALSE(ctx.is_exceeded_limit.load());
    const std::vector<uint8_t> body(8, 'E');
    ASSERT_FALSE(ctx.OnBodyChunk(body.data(), body.size(), t0));
    ASSERT_TRUE(ctx.is_exceeded_limit.load());
  }

  // 3. Final 302 without Location triggers Stage 1 immediately at header end.
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("302-noloc-stage1", "https://example.com/", "GET", {},
                      nullptr, 16, /*follow_redirects=*/true),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 302 Found\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 100\r\n", t0));
    ASSERT_FALSE(ctx.OnHeaderLine("\r\n", t0));
    ASSERT_TRUE(ctx.is_exceeded_limit.load());

    TurboHttpResponse res = CurlMultiTransport::BuildFinalResponse(
        302, CURLE_WRITE_ERROR, ctx);
    ASSERT_EQ(std::string(TurboErrorCodes::kMaxResponseBytesExceeded),
              *res.error_code());
    ASSERT_TRUE(res.error_message()->find("16") != std::string::npos);
    ASSERT_TRUE(res.error_message()->find("100") != std::string::npos);
  }

  // 4. Conflicting duplicate Content-Length skips Stage 1 and enforces Stage 2.
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("dup-cl-conflict", "https://example.com/", "GET", {},
                      nullptr, 50),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 100\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 5\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
    ASSERT_FALSE(ctx.is_exceeded_limit.load());

    const std::vector<uint8_t> small_body = {'h', 'e', 'l', 'l', 'o'};
    ASSERT_TRUE(ctx.OnBodyChunk(small_body.data(), small_body.size(), t0));
    ASSERT_FALSE(ctx.is_exceeded_limit.load());

    const std::vector<uint8_t> extra(50, 'x');
    ASSERT_FALSE(ctx.OnBodyChunk(extra.data(), extra.size(), t0));
    ASSERT_TRUE(ctx.is_exceeded_limit.load());
  }

  // 5. Invalid Content-Length ("10, 10", "abc", "-5", "+10") skips Stage 1.
  const std::vector<std::string> bad_cl_values = {
      "10, 10", "abc", "-5", "+10",
  };
  for (const auto& cl : bad_cl_values) {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("bad-cl", "https://example.com/", "GET", {}, nullptr, 4),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: " + cl + "\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
    ASSERT_FALSE(ctx.is_exceeded_limit.load());
  }

  // 6. Duplicate identical Content-Length > limit still triggers Stage 1.
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("dup-cl-same", "https://example.com/", "GET", {}, nullptr,
                      50),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 100\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 100\r\n", t0));
    ASSERT_FALSE(ctx.OnHeaderLine("\r\n", t0));
    ASSERT_TRUE(ctx.is_exceeded_limit.load());
  }

  // 7. Huge declared Content-Length (64 MiB) with maxResponseBytes == null
  //    must NOT pre-allocate tens of megabytes.
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("oom-cl", "https://example.com/", "GET", {}, nullptr,
                      std::nullopt),
        &validated, &err));
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 67108864\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));
    ASSERT_TRUE(ctx.response_body.capacity() <= static_cast<size_t>(64 * 1024));
    const std::vector<uint8_t> small = {'o', 'k'};
    ASSERT_TRUE(ctx.OnBodyChunk(small.data(), small.size(), t0));
    ASSERT_EQ(small, ctx.response_body);
  }
}

TURBO_TEST(
    CurlRequestContext_OnHeaderLine_IgnoresTrailersAndSanitizesNonUtf8AndNul) {
  const auto t0 = std::chrono::steady_clock::now();
  ValidatedCurlRequest validated;
  std::string err;
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("trl-utf8", "https://example.com/", "GET", {}, nullptr, 32),
      &validated, &err));

  CurlRequestContext ctx;
  ctx.InitializeFromRequest(validated, t0);

  // Status line with embedded NUL and invalid UTF-8 bytes (0xFF, 0xE9).
  const std::string bad_status =
      std::string("HTTP/1.1 200 O") + std::string("\0", 1) + "K\xFF\xE9\r\n";
  ASSERT_TRUE(ctx.OnHeaderLine(bad_status, t0));

  // Header value with embedded NUL, invalid UTF-8 surrogate (ED A0 80), and valid UTF-8.
  const std::string bad_hdr =
      std::string("X-Weird: a") + std::string("\0", 1) +
      "b\xFF\xED\xA0\x80\xE6\x97\xA5\r\n";
  ASSERT_TRUE(ctx.OnHeaderLine(bad_hdr, t0));

  // Header key with invalid UTF-8 and embedded NUL must also be sanitized.
  const std::string bad_key_hdr =
      std::string("X-K\xFF") + std::string("\0", 1) + "y: ok\r\n";
  ASSERT_TRUE(ctx.OnHeaderLine(bad_key_hdr, t0));
  ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));

  // Body chunk followed by HTTP/1.1 or HTTP/2 trailers (must be ignored),
  // including malformed trailer lines that resemble "HTTP/... 200".
  const std::vector<uint8_t> body = {'d', 'a', 't', 'a'};
  ASSERT_TRUE(ctx.OnBodyChunk(body.data(), body.size(), t0));
  ASSERT_TRUE(ctx.OnHeaderLine("X-Trailer: should-not-appear\r\n", t0));
  ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 999999\r\n", t0));
  ASSERT_TRUE(ctx.OnHeaderLine("HTTP/foo: 200\r\n", t0));
  ASSERT_FALSE(ctx.is_exceeded_limit.load());
  ASSERT_EQ(body, ctx.response_body);

  ASSERT_TRUE(ctx.response_headers.find("x-trailer") ==
              ctx.response_headers.end());
  ASSERT_TRUE(ctx.response_headers.find("content-length") ==
              ctx.response_headers.end());

  // Sanitized status_message and header keys/values must contain no NUL and
  // replace invalid bytes with U+FFFD (\xEF\xBF\xBD) while keeping valid UTF-8.
  ASSERT_TRUE(ctx.status_message.find('\0') == std::string::npos);
  ASSERT_TRUE(ctx.status_message.find("\xEF\xBF\xBD") != std::string::npos);

  ASSERT_TRUE(ctx.response_headers.find("x-weird") !=
              ctx.response_headers.end());
  const std::string& val = ctx.response_headers.at("x-weird")[0];
  ASSERT_TRUE(val.find('\0') == std::string::npos);
  ASSERT_TRUE(val.find("\xEF\xBF\xBD") != std::string::npos);
  ASSERT_TRUE(val.find("\xE6\x97\xA5") != std::string::npos);

  bool found_sanitized_key = false;
  for (const auto& [k, vals] : ctx.response_headers) {
    (void)vals;
    ASSERT_TRUE(k.find('\0') == std::string::npos);
    if (k.find("x-k\xEF\xBF\xBD\xEF\xBF\xBDy") != std::string::npos) {
      found_sanitized_key = true;
    }
  }
  ASSERT_TRUE(found_sanitized_key);
}

TURBO_TEST(CurlRequestContext_PhaseTransitionsAndIdleTimeoutWatchdog) {
  const auto t0 = std::chrono::steady_clock::now();

  // 1. GET request: once TCP/TLS connect completes, transitions to kReceiving
  //    and enforces receiveTimeout (idle), not connectTimeout.
  {
    const int64_t conn_ms = 500;
    const int64_t recv_ms = 200;
    TurboHttpRequest req("t-get", "https://example.com/", "GET", {}, nullptr,
                         &conn_ms, &recv_ms, nullptr, true, false, nullptr);
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(req, &validated, &err));

    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_EQ(ExecutionPhase::kConnecting, ctx.phase);

    // At +100ms, connection finishes -> transitions to kReceiving
    const auto t1 = t0 + std::chrono::milliseconds(100);
    ASSERT_TRUE(ctx.OnProgress(/*dlnow=*/0, /*ulnow=*/0, /*ultotal=*/0,
                               /*connect_completed=*/true, t1));
    ASSERT_EQ(ExecutionPhase::kReceiving, ctx.phase);

    // At +250ms (150ms since connect), receive chunk resets idle timer
    const auto t2 = t0 + std::chrono::milliseconds(250);
    const uint8_t chunk = 0x41;
    ASSERT_TRUE(ctx.OnBodyChunk(&chunk, 1, t2));
    ASSERT_FALSE(ctx.CheckPhaseTimeout(t2 + std::chrono::milliseconds(150)));

    // Remaining timeout reflects idle deadline accurately
    auto remaining = ctx.RemainingTimeoutMs(t2 + std::chrono::milliseconds(150));
    ASSERT_TRUE(remaining.has_value());
    ASSERT_EQ(50, *remaining);

    // At t2 + 200ms (total 450ms > recv_ms=200ms idle), receiveTimeout fires
    ASSERT_TRUE(ctx.CheckPhaseTimeout(t2 + std::chrono::milliseconds(200)));
    ASSERT_NE(nullptr, ctx.timed_out_error_code);
    ASSERT_EQ(std::string(TurboErrorCodes::kReceiveTimeout),
              std::string(ctx.timed_out_error_code));
  }

  // 2. POST with body: kConnecting -> kSendingBody (idle reset on upload progress)
  //    -> kReceiving on upload completion.
  {
    const int64_t conn_ms = 500;
    const int64_t send_ms = 150;
    const int64_t recv_ms = 300;
    const std::vector<uint8_t> body(1024, 0x7A);
    TurboHttpRequest req("t-post", "https://example.com/", "POST", {}, &body,
                         &conn_ms, &recv_ms, &send_ms, true, false, nullptr);
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(req, &validated, &err));

    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);

    // Connected, upload starts partially
    const auto t1 = t0 + std::chrono::milliseconds(50);
    ASSERT_TRUE(ctx.OnProgress(/*dlnow=*/0, /*ulnow=*/256, /*ultotal=*/1024,
                               /*connect_completed=*/true, t1));
    ASSERT_EQ(ExecutionPhase::kSendingBody, ctx.phase);

    // Upload makes progress at +150ms -> resets send idle timer
    const auto t2 = t1 + std::chrono::milliseconds(100);
    ASSERT_TRUE(ctx.OnProgress(/*dlnow=*/0, /*ulnow=*/512, /*ultotal=*/1024,
                               /*connect_completed=*/true, t2));
    ASSERT_EQ(ExecutionPhase::kSendingBody, ctx.phase);

    // Stall for 150ms without upload progress -> sendTimeout fires
    const auto t3 = t2 + std::chrono::milliseconds(150);
    ASSERT_FALSE(ctx.OnProgress(/*dlnow=*/0, /*ulnow=*/512, /*ultotal=*/1024,
                                /*connect_completed=*/true, t3));
    ASSERT_NE(nullptr, ctx.timed_out_error_code);
    ASSERT_EQ(std::string(TurboErrorCodes::kSendTimeout),
              std::string(ctx.timed_out_error_code));
  }

  // 3. No timeouts configured -> RemainingTimeoutMs returns nullopt
  {
    TurboHttpRequest req("t-none", "https://example.com/", "GET");
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(req, &validated, &err));

    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_FALSE(ctx.RemainingTimeoutMs(t0).has_value());
  }

  // 4. ResetForRedirectHop resets phase, timers, progress counters, and
  //    records both pretransfer and request-size baselines for hop 2+.
  {
    const int64_t conn_ms = 200;
    const int64_t recv_ms = 150;
    TurboHttpRequest req("t-redir-reset", "https://example.com/start", "GET",
                         {}, nullptr, &conn_ms, &recv_ms, nullptr, true, false,
                         nullptr);
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(req, &validated, &err));

    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ctx.phase = ExecutionPhase::kReceiving;
    ctx.last_ulnow = 128;
    ctx.last_dlnow = 64;
    ctx.last_request_size = 96;

    const auto t_hop2 = t0 + std::chrono::milliseconds(120);
    ctx.ResetForRedirectHop(/*redirect_count=*/1, /*pretransfer_time_us=*/500,
                            /*baseline_request_size=*/96, t_hop2);

    ASSERT_EQ(ExecutionPhase::kConnecting, ctx.phase);
    ASSERT_EQ(1L, ctx.last_redirect_count);
    ASSERT_EQ(static_cast<curl_off_t>(500),
              ctx.redirect_baseline_pretransfer_us);
    ASSERT_EQ(96L, ctx.redirect_baseline_request_size);
    ASSERT_EQ(static_cast<curl_off_t>(0), ctx.last_ulnow);
    ASSERT_EQ(static_cast<curl_off_t>(0), ctx.last_dlnow);
    // Hop 2 connect timer is measured from t_hop2, not t0.
    ASSERT_FALSE(ctx.CheckPhaseTimeout(t_hop2 + std::chrono::milliseconds(150)));
    // Once hop 2 connect completes (e.g. via request_size > baseline on a
    // reused Keep-Alive / HTTP/2 connection), phase transitions to kReceiving
    // and arms receiveTimeout from that instant.
    const auto t_connected = t_hop2 + std::chrono::milliseconds(10);
    ASSERT_TRUE(ctx.OnProgress(/*dlnow=*/0, /*ulnow=*/0, /*ultotal=*/0,
                               /*connect_completed=*/true, t_connected));
    ASSERT_EQ(ExecutionPhase::kReceiving, ctx.phase);
    ASSERT_FALSE(
        ctx.CheckPhaseTimeout(t_connected + std::chrono::milliseconds(100)));
    ASSERT_TRUE(
        ctx.CheckPhaseTimeout(t_connected + std::chrono::milliseconds(150)));
    ASSERT_EQ(std::string(TurboErrorCodes::kReceiveTimeout),
              std::string(ctx.timed_out_error_code));
  }
}

TURBO_TEST(CurlMultiTransport_BuildCurlHeaderList_HandlesExpectAndUserHeaders) {
  // Without user Expect header -> suppresses libcurl's automatic "Expect: 100-continue"
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("hdr1", "https://example.com/", "POST",
                      {{"Content-Type", "application/json"}}),
        &validated, &err));

    struct curl_slist* list = CurlMultiTransport::BuildCurlHeaderList(validated);
    ASSERT_NE(nullptr, list);

    bool found_content_type = false;
    bool found_empty_expect = false;
    for (struct curl_slist* node = list; node != nullptr; node = node->next) {
      std::string_view item(node->data);
      if (item == "Content-Type: application/json") found_content_type = true;
      if (item == "Expect:") found_empty_expect = true;
    }
    curl_slist_free_all(list);

    ASSERT_TRUE(found_content_type);
    ASSERT_TRUE(found_empty_expect);
  }

  // With user-supplied Expect header -> preserves user header without adding "Expect:"
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("hdr2", "https://example.com/", "POST",
                      {{"Expect", "100-continue"}}),
        &validated, &err));

    struct curl_slist* list = CurlMultiTransport::BuildCurlHeaderList(validated);
    ASSERT_NE(nullptr, list);

    bool found_user_expect = false;
    bool found_empty_expect = false;
    for (struct curl_slist* node = list; node != nullptr; node = node->next) {
      std::string_view item(node->data);
      if (item == "Expect: 100-continue") found_user_expect = true;
      if (item == "Expect:") found_empty_expect = true;
    }
    curl_slist_free_all(list);

    ASSERT_TRUE(found_user_expect);
    ASSERT_FALSE(found_empty_expect);
  }

  // Empty and whitespace-only (SP/HTAB) header values use "Name;" syntax so
  // libcurl sends an empty header rather than deleting/suppressing it.
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("hdr3", "https://example.com/", "GET",
                      {{"X-Empty", ""},
                       {"X-Spaces", "   "},
                       {"X-Tabs", "\t "},
                       {"X-Present", "ok"}}),
        &validated, &err));

    struct curl_slist* list = CurlMultiTransport::BuildCurlHeaderList(validated);
    ASSERT_NE(nullptr, list);

    bool found_empty_semicolon = false;
    bool found_spaces_semicolon = false;
    bool found_tabs_semicolon = false;
    bool found_empty_colon = false;
    bool found_present = false;
    for (struct curl_slist* node = list; node != nullptr; node = node->next) {
      std::string_view item(node->data);
      if (item == "X-Empty;") found_empty_semicolon = true;
      if (item == "X-Spaces;") found_spaces_semicolon = true;
      if (item == "X-Tabs;") found_tabs_semicolon = true;
      if (item == "X-Empty: " || item == "X-Empty:" ||
          item == "X-Spaces:    " || item == "X-Tabs: \t ") {
        found_empty_colon = true;
      }
      if (item == "X-Present: ok") found_present = true;
    }
    curl_slist_free_all(list);

    ASSERT_TRUE(found_empty_semicolon);
    ASSERT_TRUE(found_spaces_semicolon);
    ASSERT_TRUE(found_tabs_semicolon);
    ASSERT_FALSE(found_empty_colon);
    ASSERT_TRUE(found_present);
  }
}

// =============================================================================
// 5. TurboHttpExecutor: Deterministic Execution, Cancellation & Concurrency
// =============================================================================

TURBO_TEST(TurboHttpExecutor_Execute_InvalidRequest_FailsBeforeTransportAndLeavesZeroActive) {
  TurboSessionManager session_manager;
  std::atomic<int> transport_calls{0};
  TurboHttpExecutor executor(
      session_manager,
      [&](ValidatedCurlRequest /*req*/,
          std::shared_ptr<CurlRequestContext> /*ctx*/,
          std::function<void(TurboHttpResponse)> on_complete) {
        transport_calls.fetch_add(1);
        on_complete(MakeOkResponse());
      });

  // Invalid URL
  {
    auto res = ExecuteSync(
        executor, CreateRequest("bad-url", "htp://invalid url scheme", "GET"));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kConnectionError), *res.error_code());
  }

  // Invalid method
  {
    auto res = ExecuteSync(
        executor, CreateRequest("bad-method", "https://example.com/", "BAD METHOD"));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kConnectionError), *res.error_code());
  }

  // Invalid header characters
  {
    auto res = ExecuteSync(
        executor, CreateRequest("bad-hdr", "https://example.com/", "GET",
                                {{"Bad\r\nHeader", "Value"}}));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kConnectionError), *res.error_code());
  }

  ASSERT_EQ(0, transport_calls.load());
}

TURBO_TEST(TurboHttpExecutor_Execute_PostBodiesAndEmptyResponse_HandledCorrectly) {
  TurboSessionManager session_manager;
  TurboHttpExecutor executor(
      session_manager,
      [](ValidatedCurlRequest req,
         std::shared_ptr<CurlRequestContext> /*ctx*/,
         std::function<void(TurboHttpResponse)> on_complete) {
        if (req.body.has_value()) {
          on_complete(MakeOkResponse(200, "OK", *req.body));
        } else {
          on_complete(MakeOkResponse(204, "No Content", {}));
        }
      });

  // POST with payload
  {
    const std::vector<uint8_t> payload = {'h', 'e', 'l', 'l', 'o'};
    auto res = ExecuteSync(
        executor,
        CreateRequest("req-post", "https://example.com/post", "POST", {}, &payload));
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
    ASSERT_EQ(payload, *res.body());
  }

  // POST with null body -> empty 204 response safely
  {
    auto res = ExecuteSync(
        executor,
        CreateRequest("req-post-null", "https://example.com/post", "POST", {}, nullptr));
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(204), *res.status_code());
    ASSERT_EQ(std::string("No Content"), *res.status_message());
    ASSERT_TRUE(res.body()->empty());
  }
}

TURBO_TEST(TurboHttpExecutor_Cancel_CancelsInFlightRequestExactlyOnce) {
  TurboSessionManager session_manager;
  std::mutex gate_mtx;
  std::condition_variable gate_cv;
  bool started = false;
  std::shared_ptr<CurlRequestContext> captured_ctx;
  std::function<void(TurboHttpResponse)> captured_complete;

  TurboHttpExecutor executor(
      session_manager,
      [&](ValidatedCurlRequest /*req*/,
          std::shared_ptr<CurlRequestContext> ctx,
          std::function<void(TurboHttpResponse)> on_complete) {
        {
          std::lock_guard<std::mutex> lock(gate_mtx);
          captured_ctx = std::move(ctx);
          captured_complete = std::move(on_complete);
          started = true;
          gate_cv.notify_all();
        }
      });

  std::atomic<int> callback_count{0};
  std::optional<TurboHttpResponse> result_opt;

  executor.Execute(
      CreateRequest("req-cancel", "https://example.com/sleep"),
      [&](TurboHttpResponse res) {
        callback_count.fetch_add(1);
        result_opt = std::move(res);
      });

  ASSERT_TRUE(started);
  ASSERT_TRUE(executor.has_active_request("req-cancel"));
  ASSERT_EQ(static_cast<size_t>(1), executor.active_request_count());

  executor.CancelRequest("req-cancel");
  ASSERT_TRUE(captured_ctx->is_canceled.load());

  // Complete from transport side with cancel response (even if called twice,
  // executor must invoke user callback once and leave zero active).
  captured_complete(MakeCancelResponse());
  captured_complete(MakeCancelResponse());

  ASSERT_EQ(1, callback_count.load());
  ASSERT_TRUE(result_opt.has_value());
  ASSERT_EQ(std::string(TurboErrorCodes::kCancel), *result_opt->error_code());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
  ASSERT_FALSE(executor.has_active_request("req-cancel"));
}

TURBO_TEST(TurboHttpExecutor_DuplicateRequestId_OldCompletionDoesNotEraseNewEntry) {
  TurboSessionManager session_manager;
  std::vector<std::function<void(TurboHttpResponse)>> completions;

  TurboHttpExecutor executor(
      session_manager,
      [&](ValidatedCurlRequest /*req*/,
          std::shared_ptr<CurlRequestContext> /*ctx*/,
          std::function<void(TurboHttpResponse)> on_complete) {
        completions.push_back(std::move(on_complete));
      });

  int done_count = 0;
  executor.Execute(CreateRequest("dup-id"), [&](TurboHttpResponse /*res*/) {
    ++done_count;
  });
  executor.Execute(CreateRequest("dup-id"), [&](TurboHttpResponse /*res*/) {
    ++done_count;
  });

  ASSERT_EQ(static_cast<size_t>(2), completions.size());
  ASSERT_TRUE(executor.has_active_request("dup-id"));
  ASSERT_EQ(static_cast<size_t>(2), executor.active_request_count());

  // Completing the first request must NOT erase the second request's active entry.
  completions[0](MakeOkResponse());
  ASSERT_EQ(1, done_count);
  ASSERT_TRUE(executor.has_active_request("dup-id"));
  ASSERT_EQ(static_cast<size_t>(1), executor.active_request_count());

  // Completing the second request cleans up completely.
  completions[1](MakeOkResponse());
  ASSERT_EQ(2, done_count);
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
  ASSERT_FALSE(executor.has_active_request("dup-id"));
}

TURBO_TEST(TurboHttpExecutor_Shutdown_CancelsAllDuplicateAndHighConcurrencyRequests) {
  TurboSessionManager session_manager;
  std::mutex mtx;
  std::vector<std::pair<std::shared_ptr<CurlRequestContext>,
                        std::function<void(TurboHttpResponse)>>>
      in_flight;

  TurboHttpExecutor executor(
      session_manager,
      [&](ValidatedCurlRequest /*req*/,
          std::shared_ptr<CurlRequestContext> ctx,
          std::function<void(TurboHttpResponse)> on_complete) {
        std::lock_guard<std::mutex> lock(mtx);
        in_flight.emplace_back(std::move(ctx), std::move(on_complete));
      });

  constexpr int kUniqueCount = 16;
  std::atomic<int> callback_count{0};

  for (int i = 0; i < kUniqueCount; ++i) {
    executor.Execute(
        CreateRequest("req-batch-" + std::to_string(i)),
        [&](TurboHttpResponse /*res*/) { callback_count.fetch_add(1); });
  }
  // Also submit duplicate IDs.
  for (int i = 0; i < 2; ++i) {
    executor.Execute(
        CreateRequest("dup-shutdown"),
        [&](TurboHttpResponse /*res*/) { callback_count.fetch_add(1); });
  }

  ASSERT_EQ(static_cast<size_t>(kUniqueCount + 2), in_flight.size());

  executor.Shutdown();

  // Every context—including both duplicate ID contexts—must be marked canceled.
  for (auto& [ctx, complete] : in_flight) {
    ASSERT_TRUE(ctx->is_canceled.load());
    complete(MakeCancelResponse());
  }

  ASSERT_EQ(kUniqueCount + 2, callback_count.load());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());

  // Repeated Shutdown must be idempotent.
  executor.Shutdown();
}

TURBO_TEST(TurboHttpExecutor_DuplicateRequestId_CancelCancelsAllMatchingEntries) {
  TurboSessionManager session_manager;
  std::vector<std::shared_ptr<CurlRequestContext>> captured_ctxs;
  std::vector<std::function<void(TurboHttpResponse)>> completions;

  TurboHttpExecutor executor(
      session_manager,
      [&](ValidatedCurlRequest /*req*/,
          std::shared_ptr<CurlRequestContext> ctx,
          std::function<void(TurboHttpResponse)> on_complete) {
        captured_ctxs.push_back(std::move(ctx));
        completions.push_back(std::move(on_complete));
      });

  int done_count = 0;
  executor.Execute(CreateRequest("dup-cancel"),
                   [&](TurboHttpResponse /*res*/) { ++done_count; });
  executor.Execute(CreateRequest("dup-cancel"),
                   [&](TurboHttpResponse /*res*/) { ++done_count; });
  executor.Execute(CreateRequest("dup-cancel"),
                   [&](TurboHttpResponse /*res*/) { ++done_count; });
  executor.Execute(CreateRequest("other-id"),
                   [&](TurboHttpResponse /*res*/) { ++done_count; });

  ASSERT_EQ(static_cast<size_t>(4), captured_ctxs.size());
  ASSERT_EQ(static_cast<size_t>(4), executor.active_request_count());

  // Empty, unknown, and already-completed requestId cancels are safe no-ops.
  executor.CancelRequest("");
  executor.CancelRequest("unknown-nonexistent-id");
  for (const auto& ctx : captured_ctxs) {
    ASSERT_FALSE(ctx->is_canceled.load());
  }

  // Canceling "dup-cancel" must cancel ALL 3 matching entries and leave "other-id".
  executor.CancelRequest("dup-cancel");
  ASSERT_TRUE(captured_ctxs[0]->is_canceled.load());
  ASSERT_TRUE(captured_ctxs[1]->is_canceled.load());
  ASSERT_TRUE(captured_ctxs[2]->is_canceled.load());
  ASSERT_FALSE(captured_ctxs[3]->is_canceled.load());

  for (auto& complete : completions) {
    complete(MakeOkResponse());
  }
  ASSERT_EQ(4, done_count);
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
  ASSERT_FALSE(executor.has_active_request("dup-cancel"));
  ASSERT_FALSE(executor.has_active_request("other-id"));

  // Canceling already-completed IDs must also be a safe no-op.
  executor.CancelRequest("dup-cancel");
  executor.CancelRequest("other-id");
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

TURBO_TEST(TurboHttpExecutor_Execute_AfterShutdown_ReturnsCancelImmediately) {
  TurboSessionManager session_manager;
  std::atomic<int> transport_calls{0};
  TurboHttpExecutor executor(
      session_manager,
      [&](ValidatedCurlRequest /*req*/,
          std::shared_ptr<CurlRequestContext> /*ctx*/,
          std::function<void(TurboHttpResponse)> on_complete) {
        transport_calls.fetch_add(1);
        on_complete(MakeOkResponse());
      });

  executor.Shutdown();

  // Valid request after shutdown -> cancel.
  auto res = ExecuteSync(
      executor, CreateRequest("req-after-shutdown", "https://example.com/api"));
  ASSERT_NE(nullptr, res.error_code());
  ASSERT_EQ(std::string(TurboErrorCodes::kCancel), *res.error_code());

  // Invalid request after shutdown MUST STILL return cancel (shutdown precedes
  // pre-validation per native-layer.md §2.3).
  auto invalid_res = ExecuteSync(
      executor, CreateRequest("", "ftp://invalid.example.com/bad", "BAD METHOD"));
  ASSERT_NE(nullptr, invalid_res.error_code());
  ASSERT_EQ(std::string(TurboErrorCodes::kCancel), *invalid_res.error_code());
  ASSERT_EQ(0, transport_calls.load());
}

TURBO_TEST(TurboHttpExecutor_Execute_TransportException_ReturnsUnknownAndCleansUp) {
  TurboSessionManager session_manager;
  TurboHttpExecutor executor(
      session_manager,
      [](ValidatedCurlRequest /*req*/,
         std::shared_ptr<CurlRequestContext> /*ctx*/,
         std::function<void(TurboHttpResponse)> /*on_complete*/) {
        throw std::runtime_error("simulated transport failure");
      });

  auto res = ExecuteSync(
      executor, CreateRequest("req-throw", "https://example.com/api"));
  ASSERT_NE(nullptr, res.error_code());
  ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), *res.error_code());
  ASSERT_NE(nullptr, res.error_message());
  ASSERT_TRUE(res.error_message()->find("simulated transport failure") !=
              std::string::npos);
}

TURBO_TEST(TurboHttpExecutor_ExecuteAndShutdown_ConcurrentStress_CompletesSafely) {
  TurboSessionManager session_manager;
  constexpr int kRequests = 32;

  std::mutex pool_mtx;
  std::vector<std::thread> worker_threads;

  std::mutex start_mtx;
  std::condition_variable start_cv;
  int started = 0;

  TurboHttpExecutor executor(
      session_manager,
      [&](ValidatedCurlRequest /*req*/,
          std::shared_ptr<CurlRequestContext> ctx,
          std::function<void(TurboHttpResponse)> on_complete) {
        {
          std::lock_guard<std::mutex> lock(start_mtx);
          ++started;
          start_cv.notify_one();
        }

        std::lock_guard<std::mutex> lock(pool_mtx);
        worker_threads.emplace_back(
            [ctx = std::move(ctx), on_complete = std::move(on_complete)]() {
              if (ctx->is_canceled.load()) {
                on_complete(MakeCancelResponse());
              } else {
                on_complete(MakeOkResponse());
              }
            });
      });

  std::mutex done_mtx;
  std::condition_variable done_cv;
  int completed = 0;

  std::thread shutdown_thread([&]() {
    {
      std::unique_lock<std::mutex> lock(start_mtx);
      start_cv.wait_for(lock, std::chrono::seconds(5),
                        [&] { return started >= 4; });
    }
    executor.Shutdown();
  });

  for (int i = 0; i < kRequests; ++i) {
    executor.Execute(
        CreateRequest("stress-" + std::to_string(i)),
        [&](TurboHttpResponse /*res*/) {
          {
            std::lock_guard<std::mutex> lock(done_mtx);
            ++completed;
            done_cv.notify_one();
          }
        });
  }

  shutdown_thread.join();
  {
    std::lock_guard<std::mutex> lock(pool_mtx);
    for (auto& t : worker_threads) {
      if (t.joinable()) t.join();
    }
  }

  std::unique_lock<std::mutex> lock(done_mtx);
  ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(5),
                               [&] { return completed == kRequests; }));
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

TURBO_TEST(CurlRequestContext_BuildFinalResponse_EnforcesErrorPriority) {
  const auto t0 = std::chrono::steady_clock::now();
  ValidatedCurlRequest validated;
  std::string err;
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("prio", "https://example.com/", "GET", {}, nullptr, 16),
      &validated, &err));

  // 1. maxResponseBytesExceeded takes top priority over timeout and cancel.
  {
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ctx.is_exceeded_limit.store(true);
    ctx.timed_out_error_code = TurboErrorCodes::kReceiveTimeout;
    ctx.is_canceled.store(true);

    TurboHttpResponse res = CurlMultiTransport::BuildFinalResponse(
        200, CURLE_ABORTED_BY_CALLBACK, ctx);
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kMaxResponseBytesExceeded),
              *res.error_code());
  }

  // 2. Phase timeout takes priority over cancel/CURLE_ABORTED_BY_CALLBACK and
  //    callback_exception.
  {
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ctx.timed_out_error_code = TurboErrorCodes::kSendTimeout;
    ctx.is_canceled.store(true);
    ctx.callback_exception.store(true);
    ctx.callback_exception_message = "callback boom";

    TurboHttpResponse res = CurlMultiTransport::BuildFinalResponse(
        0, CURLE_ABORTED_BY_CALLBACK, ctx);
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kSendTimeout), *res.error_code());
  }

  // 3. Cancel takes priority over callback_exception (unknown).
  {
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ctx.is_canceled.store(true);
    ctx.callback_exception.store(true);
    ctx.callback_exception_message = "callback boom";

    TurboHttpResponse res = CurlMultiTransport::BuildFinalResponse(
        0, CURLE_ABORTED_BY_CALLBACK, ctx);
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kCancel), *res.error_code());
  }

  // 4. Non-canceled callback_exception in XferInfoCallback produces
  //    CURLE_ABORTED_BY_CALLBACK from libcurl and must classify as unknown,
  //    NOT cancel.
  {
    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ctx.callback_exception.store(true);
    ctx.callback_exception_message = "xferinfo threw";

    TurboHttpResponse res = CurlMultiTransport::BuildFinalResponse(
        0, CURLE_ABORTED_BY_CALLBACK, ctx);
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), *res.error_code());
    ASSERT_NE(nullptr, res.error_message());
    ASSERT_TRUE(res.error_message()->find("xferinfo threw") !=
                std::string::npos);
  }
}

// =============================================================================
// 6. Real CurlMultiTransport Loopback Verification (No External Network)
// =============================================================================

TURBO_TEST(CurlMultiTransport_Loopback_EmptyPostRedirectAndCancel) {
  std::atomic<bool> release_slow{false};
  std::mutex slow_mtx;
  std::condition_variable slow_cv;

  LoopbackHttpServer server([&](int client_fd,
                                const RecordedHttpRequest& req) {
    if (req.method == "POST" && req.target == "/empty") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 Created\r\n"
          "Content-Length: 2\r\n"
          "Connection: close\r\n"
          "\r\n"
          "ok");
    } else if (req.method == "GET" && req.target == "/redirect") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: /final\r\n"
          "X-Redirect-Only: drop-me\r\n"
          "Content-Length: 4096\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.method == "GET" && req.target == "/final") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 Done\r\n"
          "X-Final: kept\r\n"
          "Content-Length: 4\r\n"
          "Connection: close\r\n"
          "\r\n"
          "done");
    } else if (req.method == "GET" && req.target == "/slow") {
      std::unique_lock<std::mutex> lock(slow_mtx);
      slow_cv.wait_for(lock, std::chrono::seconds(5),
                       [&] { return release_slow.load(); });
    }
  });

  const std::string base_url =
      "http://127.0.0.1:" + std::to_string(server.port());

  TurboSessionManager session_manager;
  TurboHttpExecutor executor(session_manager);

  // 1. Empty-body POST must complete cleanly without hanging on stdin.
  {
    auto res = ExecuteSync(
        executor, CreateRequest("lb-post", base_url + "/empty", "POST", {}, nullptr));
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
    ASSERT_EQ(std::string("Created"), *res.status_message());
    ASSERT_EQ(std::vector<uint8_t>({'o', 'k'}), *res.body());
  }

  // 2. Redirect follow drops intermediate 302 headers and ignores 302 Content-Length.
  {
    auto res = ExecuteSync(
        executor,
        CreateRequest("lb-redir", base_url + "/redirect", "GET", {}, nullptr,
                      /*max_response_bytes=*/64, /*follow_redirects=*/true));
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
    ASSERT_EQ(std::string("Done"), *res.status_message());
    ASSERT_TRUE(res.headers().find("x-redirect-only") == res.headers().end());
    ASSERT_EQ(std::string("kept"), res.headers().at("x-final")[0]);
    ASSERT_EQ(std::vector<uint8_t>({'d', 'o', 'n', 'e'}), *res.body());
  }

  // 3. In-flight slow request canceled promptly via curl_multi_wakeup().
  {
    std::mutex mtx;
    std::condition_variable cv;
    std::optional<TurboHttpResponse> result_opt;

    executor.Execute(
        CreateRequest("lb-slow", base_url + "/slow", "GET"),
        [&](TurboHttpResponse res) {
          {
            std::lock_guard<std::mutex> lock(mtx);
            result_opt = std::move(res);
            cv.notify_one();
          }
        });

    ASSERT_TRUE(executor.has_active_request("lb-slow"));
    executor.CancelRequest("lb-slow");

    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return result_opt.has_value(); }));
    ASSERT_NE(nullptr, result_opt->error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kCancel), *result_opt->error_code());
  }

  executor.Shutdown();
  session_manager.Shutdown();
  {
    std::lock_guard<std::mutex> lock(slow_mtx);
    release_slow.store(true);
    slow_cv.notify_all();
  }
  server.Stop();
}

TURBO_TEST(CurlHelpers_ValidateCurlRequest_MoveOverloadTransfersBodyWithoutCopy) {
  std::optional<std::vector<uint8_t>> body = std::vector<uint8_t>(4096, 0xAB);
  const uint8_t* original_ptr = body->data();

  TurboHttpRequest request("req-move", "https://example.com/upload", "POST", {},
                           std::move(body), nullptr, nullptr, nullptr, true,
                           false, nullptr);

  ValidatedCurlRequest validated;
  std::string err;
  ASSERT_TRUE(ValidateCurlRequest(std::move(request), &validated, &err));
  ASSERT_TRUE(validated.body.has_value());
  ASSERT_EQ(static_cast<size_t>(4096), validated.body->size());
  // Buffer ownership moved directly without copying payload bytes.
  ASSERT_EQ(original_ptr, validated.body->data());
}

TURBO_TEST(CurlRequestContext_RemainingTimeoutMs_ReturnsZeroWhenAlreadyExpired) {
  const auto t0 = std::chrono::steady_clock::now();
  const int64_t conn_ms = 100;
  TurboHttpRequest req("t-exp", "https://example.com/", "GET", {}, nullptr,
                       &conn_ms, nullptr, nullptr, true, false, nullptr);
  ValidatedCurlRequest validated;
  std::string err;
  ASSERT_TRUE(ValidateCurlRequest(req, &validated, &err));

  CurlRequestContext ctx;
  ctx.InitializeFromRequest(validated, t0);

  // At or past deadline, RemainingTimeoutMs must return 0 (no extra sleep).
  auto rem_exact = ctx.RemainingTimeoutMs(t0 + std::chrono::milliseconds(100));
  ASSERT_TRUE(rem_exact.has_value());
  ASSERT_EQ(0, *rem_exact);

  auto rem_past = ctx.RemainingTimeoutMs(t0 + std::chrono::milliseconds(250));
  ASSERT_TRUE(rem_past.has_value());
  ASSERT_EQ(0, *rem_past);
}

TURBO_TEST(CurlMultiTransport_Loopback_NoTimeoutCancelAndEasyHandleReuse) {
  std::atomic<bool> release_slow{false};
  std::mutex slow_mtx;
  std::condition_variable slow_cv;

  LoopbackHttpServer server([&](int client_fd,
                                const RecordedHttpRequest& req) {
    if (req.method == "GET" && req.target == "/ping") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 4\r\n"
          "Connection: close\r\n"
          "\r\n"
          "pong");
    } else if (req.method == "GET" && req.target == "/slow") {
      std::unique_lock<std::mutex> lock(slow_mtx);
      slow_cv.wait_for(lock, std::chrono::seconds(5),
                       [&] { return release_slow.load(); });
    }
  });

  const std::string base_url =
      "http://127.0.0.1:" + std::to_string(server.port());

  TurboSessionManager session_manager;
  TurboHttpExecutor executor(session_manager);

  // 1. Sequential requests with no timeouts (CURLOPT_NOPROGRESS = 1L) exercise
  //    easy-handle pooling & curl_easy_reset() reuse across requests.
  for (int i = 0; i < 4; ++i) {
    TurboHttpRequest req("reuse-" + std::to_string(i), base_url + "/ping",
                         "GET");
    auto res = ExecuteSync(executor, std::move(req));
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
    ASSERT_EQ(std::vector<uint8_t>({'p', 'o', 'n', 'g'}), *res.body());
  }

  // 2. Cancellation still aborts promptly even when no timeouts are configured.
  {
    std::mutex mtx;
    std::condition_variable cv;
    std::optional<TurboHttpResponse> result_opt;

    TurboHttpRequest slow_req("no-timeout-cancel", base_url + "/slow", "GET");
    executor.Execute(std::move(slow_req), [&](TurboHttpResponse res) {
      {
        std::lock_guard<std::mutex> lock(mtx);
        result_opt = std::move(res);
        cv.notify_one();
      }
    });

    ASSERT_TRUE(executor.has_active_request("no-timeout-cancel"));
    executor.CancelRequest("no-timeout-cancel");

    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return result_opt.has_value(); }));
    ASSERT_NE(nullptr, result_opt->error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kCancel), *result_opt->error_code());
  }

  executor.Shutdown();
  session_manager.Shutdown();
  {
    std::lock_guard<std::mutex> lock(slow_mtx);
    release_slow.store(true);
    slow_cv.notify_all();
  }
  server.Stop();
}

TURBO_TEST(CurlHelpers_ValidateCurlRequest_ValidatesPortsAndIpv6Authorities) {
  ValidatedCurlRequest validated;
  std::string err;

  // Valid ports and IPv6 literals
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("p1", "http://example.com:1/"), &validated, &err));
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("p2", "https://example.com:65535/api"), &validated, &err));
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("p3", "http://[::1]/"), &validated, &err));
  ASSERT_TRUE(ValidateCurlRequest(
      CreateRequest("p4", "https://[::1]:8443/v1"), &validated, &err));

  // Invalid ports and malformed IPv6 suffixes
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("ip1", "http://example.com:0/"), &validated, &err));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("ip2", "http://example.com:65536/"), &validated, &err));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("ip3", "http://example.com:abc/"), &validated, &err));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("ip4", "http://example.com:/"), &validated, &err));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("ip5", "http://example.com:80:80/"), &validated, &err));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("ip6", "http://[::1]garbage/"), &validated, &err));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("ip7", "http://[::1]:99999/"), &validated, &err));
  ASSERT_FALSE(ValidateCurlRequest(
      CreateRequest("ip8", "http://[]/"), &validated, &err));
}

TURBO_TEST(CurlRequestContext_RedirectWithBodyAndInformational1xx_HandledSafely) {
  const auto t0 = std::chrono::steady_clock::now();

  // 1. 100 Continue must preserve kSendingBody phase and refresh send activity.
  {
    const std::vector<uint8_t> req_body(128, 0x33);
    const int64_t send_ms = 150;
    TurboHttpRequest req("r-100", "https://example.com/upload", "POST", {},
                         &req_body, nullptr, nullptr, &send_ms, true, false,
                         nullptr);
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(req, &validated, &err));

    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ctx.phase = ExecutionPhase::kSendingBody;

    const auto t1 = t0 + std::chrono::milliseconds(100);
    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 100 Continue\r\n", t1));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t1));
    ASSERT_EQ(ExecutionPhase::kSendingBody, ctx.phase);
    // Because 100 Continue refreshed last_send_activity at t0+100ms, t0+200ms
    // (100ms elapsed < 150ms) must NOT time out, whereas t0+250ms MUST.
    ASSERT_FALSE(ctx.CheckPhaseTimeout(t0 + std::chrono::milliseconds(200)));
    ASSERT_TRUE(ctx.CheckPhaseTimeout(t0 + std::chrono::milliseconds(250)));
    ASSERT_EQ(std::string(TurboErrorCodes::kSendTimeout),
              std::string(ctx.timed_out_error_code));

    // Subsequent 200 OK transitions to kReceiving cleanly.
    ctx.timed_out_error_code = nullptr;
    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t1));
    ASSERT_EQ(ExecutionPhase::kReceiving, ctx.phase);
  }

  // 2. 302 intermediate body exceeding maxResponseBytes must be discarded
  //    without aborting or contaminating the final 200 body.
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("r-302-body", "https://example.com/start", "GET", {},
                      nullptr, /*max_response_bytes=*/16,
                      /*follow_redirects=*/true),
        &validated, &err));

    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);

    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 302 Found\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Location: /final\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 200\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));

    const std::vector<uint8_t> html_body(200, 'X');
    ASSERT_TRUE(ctx.OnBodyChunk(html_body.data(), html_body.size(), t0));
    ASSERT_FALSE(ctx.is_exceeded_limit.load());
    ASSERT_TRUE(ctx.response_body.empty());

    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 200 OK\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 5\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));

    const std::vector<uint8_t> final_body = {'f', 'i', 'n', 'a', 'l'};
    ASSERT_TRUE(ctx.OnBodyChunk(final_body.data(), final_body.size(), t0));

    TurboHttpResponse res =
        CurlMultiTransport::BuildFinalResponse(200, CURLE_OK, ctx);
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(final_body, *res.body());
  }

  // 3. 3xx response without a Location header (or 300 Multiple Choices) is a
  //    final response whose body must be preserved and bounded by maxResponseBytes.
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("r-300-final", "https://example.com/choices", "GET", {},
                      nullptr, /*max_response_bytes=*/16,
                      /*follow_redirects=*/true),
        &validated, &err));

    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 300 Multiple Choices\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 7\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("\r\n", t0));

    const std::vector<uint8_t> choices = {'c', 'h', 'o', 'i', 'c', 'e', 's'};
    ASSERT_TRUE(ctx.OnBodyChunk(choices.data(), choices.size(), t0));

    TurboHttpResponse res =
        CurlMultiTransport::BuildFinalResponse(300, CURLE_OK, ctx);
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(300), *res.status_code());
    ASSERT_EQ(choices, *res.body());
  }

  // 4. 302 without Location header triggers Stage 1 immediately at header end.
  {
    ValidatedCurlRequest validated;
    std::string err;
    ASSERT_TRUE(ValidateCurlRequest(
        CreateRequest("r-302-noloc", "https://example.com/noloc", "GET", {},
                      nullptr, /*max_response_bytes=*/4,
                      /*follow_redirects=*/true),
        &validated, &err));

    CurlRequestContext ctx;
    ctx.InitializeFromRequest(validated, t0);
    ASSERT_TRUE(ctx.OnHeaderLine("HTTP/1.1 302 Found\r\n", t0));
    ASSERT_TRUE(ctx.OnHeaderLine("Content-Length: 8\r\n", t0));
    ASSERT_FALSE(ctx.OnHeaderLine("\r\n", t0));
    ASSERT_TRUE(ctx.is_exceeded_limit.load());
  }

  // 5. Callback exception flag maps cleanly to unknown error.
  {
    CurlRequestContext ctx;
    ctx.callback_exception.store(true);
    ctx.callback_exception_message = "out of memory";
    TurboHttpResponse res =
        CurlMultiTransport::BuildFinalResponse(200, CURLE_WRITE_ERROR, ctx);
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), *res.error_code());
    ASSERT_TRUE(res.error_message()->find("out of memory") != std::string::npos);
  }
}

TURBO_TEST(CurlMultiTransport_Loopback_RedirectHtmlBodyGetWithBodyAndMaxRedirs) {
  std::atomic<bool> release_stall{false};
  std::mutex stall_mtx;
  std::condition_variable stall_cv;

  LoopbackHttpServer server([&](int client_fd,
                                const RecordedHttpRequest& req) {
    if (req.method == "GET" && req.target == "/redir-body") {
      const std::string html(200, 'R');
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: /final-body\r\n"
          "Content-Length: " +
              std::to_string(html.size()) +
              "\r\n"
              "Connection: close\r\n"
              "\r\n" +
              html);
    } else if (req.method == "GET" && req.target == "/final-body") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 5\r\n"
          "Connection: close\r\n"
          "\r\n"
          "final");
    } else if ((req.method == "GET" || req.method == "HEAD") &&
               req.target == "/empty-body-ok") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.method == "GET" && req.target == "/loop") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: /loop\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.method == "GET" && req.target == "/choices-300") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 300 Multiple Choices\r\n"
          "Content-Length: 7\r\n"
          "Connection: close\r\n"
          "\r\n"
          "choices");
    } else if (req.method == "GET" && req.target == "/redir-ftp") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: ftp://127.0.0.1/blocked\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.method == "GET" && req.target == "/stall-body") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 100\r\n"
          "Connection: close\r\n"
          "\r\n"
          "hi");
      std::unique_lock<std::mutex> lock(stall_mtx);
      stall_cv.wait_for(lock, std::chrono::seconds(5),
                        [&] { return release_stall.load(); });
    } else {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 405 Method Not Allowed\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    }
  });

  const std::string base_url =
      "http://127.0.0.1:" + std::to_string(server.port());

  TurboSessionManager session_manager;
  TurboHttpExecutor executor(session_manager);

  // 1. 302 response carrying a 200-byte HTML body with maxResponseBytes=32
  //    must succeed and return only the final 5-byte body.
  {
    auto res = ExecuteSync(
        executor,
        CreateRequest("lb-redir-html", base_url + "/redir-body", "GET", {},
                      nullptr, /*max_response_bytes=*/32,
                      /*follow_redirects=*/true));
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
    ASSERT_EQ(std::vector<uint8_t>({'f', 'i', 'n', 'a', 'l'}), *res.body());
  }

  // 2. GET/HEAD with non-empty body rejected at pre-validation; empty body allowed.
  {
    const std::vector<uint8_t> body = {'q', '=', '1'};
    auto res_get = ExecuteSync(
        executor,
        CreateRequest("lb-get-body", base_url + "/empty-body-ok", "GET", {},
                      &body));
    ASSERT_NE(nullptr, res_get.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kConnectionError),
              *res_get.error_code());

    const std::vector<uint8_t> empty_body;
    auto res_get_empty = ExecuteSync(
        executor,
        CreateRequest("lb-get-empty", base_url + "/empty-body-ok", "get", {},
                      &empty_body));
    ASSERT_TRUE(res_get_empty.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res_get_empty.status_code());

    auto res_head_empty = ExecuteSync(
        executor,
        CreateRequest("lb-head-empty", base_url + "/empty-body-ok", "head", {},
                      &empty_body));
    ASSERT_TRUE(res_head_empty.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res_head_empty.status_code());
  }

  // 3. Infinite redirect loop is capped by CURLOPT_MAXREDIRS -> connectionError.
  {
    auto res = ExecuteSync(
        executor, CreateRequest("lb-redir-loop", base_url + "/loop", "GET"));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kConnectionError), *res.error_code());
  }

  // 4. 300 Multiple Choices without Location is not redirected; body is preserved.
  {
    auto res = ExecuteSync(
        executor,
        CreateRequest("lb-300", base_url + "/choices-300", "GET", {}, nullptr,
                      /*max_response_bytes=*/32, /*follow_redirects=*/true));
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(300), *res.status_code());
    ASSERT_EQ(std::vector<uint8_t>({'c', 'h', 'o', 'i', 'c', 'e', 's'}),
              *res.body());
  }

  // 5. Redirect to non-HTTP scheme (ftp://) is blocked -> connectionError.
  {
    auto res = ExecuteSync(
        executor, CreateRequest("lb-redir-ftp", base_url + "/redir-ftp", "GET"));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kConnectionError), *res.error_code());
  }

  // 6. Stalled body delivery triggers receiveTimeout through real transport.
  {
    const int64_t connect_ms = 5000;
    const int64_t receive_ms = 150;
    TurboHttpRequest req("lb-recv-timeout", base_url + "/stall-body", "GET", {},
                         nullptr, &connect_ms, &receive_ms, nullptr, true,
                         false, nullptr);
    auto res = ExecuteSync(executor, req);
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kReceiveTimeout), *res.error_code());
  }

  executor.Shutdown();
  session_manager.Shutdown();
  {
    std::lock_guard<std::mutex> lock(stall_mtx);
    release_stall.store(true);
    stall_cv.notify_all();
  }
  server.Stop();
}

TURBO_TEST(
    CurlMultiTransport_Loopback_WireHeadersFragmentTrailersSanitizeAnd307308) {
  LoopbackHttpServer server([](int client_fd, const RecordedHttpRequest& req) {
    if (req.target == "/wire?k=1") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 2\r\n"
          "Connection: close\r\n"
          "\r\n"
          "ok");
    } else if (req.target == "/chunked-trailer") {
      const std::string resp =
          std::string("HTTP/1.1 200 O\xFFK\r\n") +
          "Transfer-Encoding: chunked\r\n"
          "X-Raw: hi\xE9there\r\n"
          "Trailer: X-Trailer, Content-Length\r\n"
          "Connection: close\r\n"
          "\r\n"
          "5\r\n"
          "hello\r\n"
          "0\r\n"
          "X-Trailer: leaked\r\n"
          "Content-Length: 999999\r\n"
          "\r\n";
      LoopbackHttpServer::SendAll(client_fd, resp);
    } else if (req.method == "POST" && req.target == "/redir-307") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 307 Temporary Redirect\r\n"
          "Location: /echo-post\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.method == "POST" && req.target == "/redir-308") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 308 Permanent Redirect\r\n"
          "Location: /echo-post\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.method == "POST" && req.target == "/echo-post") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: " +
              std::to_string(req.body.size()) +
              "\r\n"
              "Connection: close\r\n"
              "\r\n" +
              req.body);
    } else if (req.target == "/nofollow-302") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: /echo-post\r\n"
          "Content-Length: 9\r\n"
          "Connection: close\r\n"
          "\r\n"
          "movedbody");
    } else {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 404 Not Found\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    }
  });

  TurboSessionManager session_manager;
  TurboHttpExecutor executor(session_manager);

  // 1. Empty & whitespace-only header values transmitted on wire, case-distinct
  //    headers preserved, #fragment stripped, and lowercase method uppercased.
  {
    auto res = ExecuteSync(
        executor,
        CreateRequest("wire-1", server.Url("/wire?k=1#ignored-frag"), "get",
                      {{"X-Empty", ""},
                       {"X-Spaces", "   "},
                       {"X-Dup", "one"},
                       {"x-dup", "two"}}));
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());

    const auto recorded = server.recorded_requests();
    ASSERT_FALSE(recorded.empty());
    const auto& last = recorded.back();
    ASSERT_EQ(std::string("GET"), last.method);
    ASSERT_EQ(std::string("/wire?k=1"), last.target);
    ASSERT_TRUE(last.headers.find("x-empty") != last.headers.end());
    ASSERT_EQ(std::string(""), last.headers.at("x-empty"));
    ASSERT_TRUE(last.headers.find("x-spaces") != last.headers.end());
    ASSERT_EQ(std::string(""), last.headers.at("x-spaces"));
    ASSERT_TRUE(last.multi_headers.find("x-dup") != last.multi_headers.end());
    ASSERT_EQ(static_cast<size_t>(2), last.multi_headers.at("x-dup").size());
  }

  // 2. Chunked trailers (including oversized Content-Length) are ignored and
  //    non-UTF-8 statusMessage / header values are sanitized to U+FFFD.
  {
    auto res = ExecuteSync(
        executor,
        CreateRequest("wire-trailer", server.Url("/chunked-trailer"), "GET", {},
                      nullptr, /*max_response_bytes=*/32));
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
    ASSERT_EQ(std::vector<uint8_t>({'h', 'e', 'l', 'l', 'o'}), *res.body());
    ASSERT_TRUE(res.headers().find("x-trailer") == res.headers().end());
    ASSERT_NE(nullptr, res.status_message());
    ASSERT_TRUE(res.status_message()->find("\xEF\xBF\xBD") !=
                std::string::npos);
    ASSERT_TRUE(res.headers().find("x-raw") != res.headers().end());
    ASSERT_TRUE(res.headers().at("x-raw")[0].find("\xEF\xBF\xBD") !=
                std::string::npos);
  }

  // 3. 307 Temporary Redirect preserves POST method and resends request body.
  {
    const std::vector<uint8_t> payload = {'p', 'a', 'y', '3', '0', '7'};
    auto res = ExecuteSync(
        executor,
        CreateRequest("wire-307", server.Url("/redir-307"), "POST", {},
                      &payload));
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
    ASSERT_EQ(payload, *res.body());
  }

  // 4. 308 Permanent Redirect preserves POST method and resends request body.
  {
    const std::vector<uint8_t> payload = {'p', 'a', 'y', '3', '0', '8'};
    auto res = ExecuteSync(
        executor,
        CreateRequest("wire-308", server.Url("/redir-308"), "POST", {},
                      &payload));
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
    ASSERT_EQ(payload, *res.body());
  }

  // 5. followRedirects=false returns 302 with Location and body (and enforces
  //    maxResponseBytes on that 302 body).
  {
    auto res_ok = ExecuteSync(
        executor,
        CreateRequest("wire-nf-ok", server.Url("/nofollow-302"), "GET", {},
                      nullptr, /*max_response_bytes=*/32,
                      /*follow_redirects=*/false));
    ASSERT_TRUE(res_ok.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(302), *res_ok.status_code());
    ASSERT_EQ(std::string("/echo-post"), res_ok.headers().at("location")[0]);
    ASSERT_EQ(std::vector<uint8_t>({'m', 'o', 'v', 'e', 'd', 'b', 'o', 'd', 'y'}),
              *res_ok.body());

    auto res_over = ExecuteSync(
        executor,
        CreateRequest("wire-nf-over", server.Url("/nofollow-302"), "GET", {},
                      nullptr, /*max_response_bytes=*/4,
                      /*follow_redirects=*/false));
    ASSERT_NE(nullptr, res_over.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kMaxResponseBytesExceeded),
              *res_over.error_code());
  }

  executor.Shutdown();
  session_manager.Shutdown();
  server.Stop();
}

TURBO_TEST(
    TurboHttpExecutor_ConcurrentAndReentrantShutdown_WaitsSafelyWithoutSelfJoin) {
  // Subcase A: Concurrent external Shutdown() callers all wait until the
  // event loop finishes executing in-flight completion callbacks.
  {
    LoopbackHttpServer server([](const RecordedHttpRequest& /*req*/) {
      return std::string(
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 2\r\n"
          "Connection: close\r\n"
          "\r\n"
          "ok");
    });

    TurboSessionManager session_manager;
    TurboHttpExecutor executor(session_manager);

    std::mutex gate_mtx;
    std::condition_variable gate_cv;
    bool in_callback = false;
    bool release_callback = false;
    std::atomic<bool> callback_finished{false};
    std::atomic<int> callback_calls{0};

    executor.Execute(
        CreateRequest("conc-shutdown-req", server.Url("/ok")),
        [&](TurboHttpResponse /*res*/) {
          callback_calls.fetch_add(1);
          {
            std::lock_guard<std::mutex> lock(gate_mtx);
            in_callback = true;
            gate_cv.notify_all();
          }

          std::unique_lock<std::mutex> lock(gate_mtx);
          gate_cv.wait_for(lock, std::chrono::seconds(5),
                           [&] { return release_callback; });
          callback_finished.store(true, std::memory_order_release);
        });

    {
      std::unique_lock<std::mutex> lock(gate_mtx);
      ASSERT_TRUE(gate_cv.wait_for(lock, std::chrono::seconds(5),
                                   [&] { return in_callback; }));
    }

    std::mutex start_mtx;
    std::condition_variable start_cv;
    int shutdown_threads_started = 0;
    std::atomic<int> shutdown_finished{0};
    std::atomic<bool> s1_saw_callback_done{false};
    std::atomic<bool> s2_saw_callback_done{false};

    auto run_shutdown = [&](std::atomic<bool>& saw_done) {
      {
        std::lock_guard<std::mutex> lock(start_mtx);
        ++shutdown_threads_started;
        start_cv.notify_all();
      }
      executor.Shutdown();
      saw_done.store(callback_finished.load(std::memory_order_acquire),
                     std::memory_order_release);
      shutdown_finished.fetch_add(1);
    };

    std::thread s1(run_shutdown, std::ref(s1_saw_callback_done));
    std::thread s2(run_shutdown, std::ref(s2_saw_callback_done));

    {
      std::unique_lock<std::mutex> lock(start_mtx);
      ASSERT_TRUE(start_cv.wait_for(lock, std::chrono::seconds(5),
                                    [&] { return shutdown_threads_started == 2; }));
    }

    // Confirm both concurrent Shutdown() threads remain blocked while the
    // in-flight callback is still running before releasing the callback.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ASSERT_EQ(0, shutdown_finished.load());

    // Release callback after verifying both Shutdown() callers are waiting;
    // both must observe callback_finished == true upon returning from Shutdown().
    {
      std::lock_guard<std::mutex> lock(gate_mtx);
      release_callback = true;
      gate_cv.notify_all();
    }

    s1.join();
    s2.join();
    ASSERT_EQ(2, shutdown_finished.load());
    ASSERT_TRUE(s1_saw_callback_done.load());
    ASSERT_TRUE(s2_saw_callback_done.load());
    ASSERT_EQ(1, callback_calls.load());
    ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());

    session_manager.Shutdown();
    server.Stop();
  }

  // Subcase B: Reentrant Shutdown() from inside a completion callback running
  // on the event-loop thread must NOT deadlock or std::terminate (self-join).
  {
    LoopbackHttpServer server([](const RecordedHttpRequest& /*req*/) {
      return std::string(
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 2\r\n"
          "Connection: close\r\n"
          "\r\n"
          "ok");
    });

    TurboSessionManager session_manager;
    TurboHttpExecutor executor(session_manager);

    std::mutex done_mtx;
    std::condition_variable done_cv;
    bool callback_done = false;
    std::atomic<int> callback_calls{0};

    executor.Execute(
        CreateRequest("reentrant-shutdown-cb", server.Url("/ok")),
        [&](TurboHttpResponse res) {
          callback_calls.fetch_add(1);
          ASSERT_TRUE(res.error_code() == nullptr);
          executor.Shutdown();  // Reentrant on event-loop thread.
          {
            std::lock_guard<std::mutex> lock(done_mtx);
            callback_done = true;
            done_cv.notify_one();
          }
        });

    {
      std::unique_lock<std::mutex> lock(done_mtx);
      ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(5),
                                   [&] { return callback_done; }));
    }

    // External Shutdown() completes final event-loop join safely.
    executor.Shutdown();
    ASSERT_EQ(1, callback_calls.load());
    ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());

    session_manager.Shutdown();
    server.Stop();
  }
}

TURBO_TEST(CurlMultiTransport_Loopback_RedirectNextHopResetsPhaseTimer) {
  std::mutex stall_mtx;
  std::condition_variable stall_cv;
  bool release_stall = false;

  LoopbackHttpServer server([&](int client_fd,
                                const RecordedHttpRequest& req) {
    if (req.target == "/hop1") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: /hop2-slow\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.target == "/hop2-slow") {
      // Stall response headers on hop 2 to trigger hop 2 receiveTimeout.
      std::unique_lock<std::mutex> lock(stall_mtx);
      stall_cv.wait_for(lock, std::chrono::seconds(5),
                        [&] { return release_stall; });
    }
  });

  TurboSessionManager session_manager;
  TurboHttpExecutor executor(session_manager);

  const int64_t connect_ms = 5000;
  const int64_t receive_ms = 150;
  TurboHttpRequest req("redir-hop2-timeout", server.Url("/hop1"), "GET", {},
                       nullptr, &connect_ms, &receive_ms, nullptr, true, false,
                       nullptr);
  auto res = ExecuteSync(executor, req);
  ASSERT_NE(nullptr, res.error_code());
  ASSERT_EQ(std::string(TurboErrorCodes::kReceiveTimeout), *res.error_code());

  {
    std::lock_guard<std::mutex> lock(stall_mtx);
    release_stall = true;
    stall_cv.notify_all();
  }
  executor.Shutdown();
  session_manager.Shutdown();
  server.Stop();
}

TURBO_TEST(
    CurlMultiTransport_Loopback_KeepAliveRedirectReuseHopArmsReceiveTimeout) {
  std::mutex stall_mtx;
  std::condition_variable stall_cv;
  bool release_stall = false;

  // Enable HTTP/1.1 Keep-Alive so libcurl reuses the exact same TCP connection
  // for hop 2 without performing a fresh connect/TLS handshake.
  LoopbackHttpServer server(
      [&](int client_fd, const RecordedHttpRequest& req) {
        if (req.target == "/hop1-ka") {
          LoopbackHttpServer::SendAll(
              client_fd,
              "HTTP/1.1 302 Found\r\n"
              "Location: /hop2-ka-slow\r\n"
              "Content-Length: 0\r\n"
              "Connection: keep-alive\r\n"
              "\r\n");
        } else if (req.target == "/hop2-ka-slow") {
          std::unique_lock<std::mutex> lock(stall_mtx);
          stall_cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return release_stall; });
        }
      },
      /*keep_alive=*/true);

  TurboSessionManager session_manager;
  TurboHttpExecutor executor(session_manager);

  // connectTimeoutMs == null, receiveTimeoutMs == 150ms: if hop 2 gets stuck in
  // kConnecting on a reused connection, receiveTimeout would never fire.
  const int64_t receive_ms = 150;
  TurboHttpRequest req("redir-ka-reuse", server.Url("/hop1-ka"), "GET", {},
                       nullptr, nullptr, &receive_ms, nullptr, true, false,
                       nullptr);
  auto res = ExecuteSync(executor, req);
  ASSERT_NE(nullptr, res.error_code());
  ASSERT_EQ(std::string(TurboErrorCodes::kReceiveTimeout), *res.error_code());

  // Verify both hops traveled over a single reused TCP connection.
  ASSERT_EQ(1, server.accepted_connection_count());
  ASSERT_EQ(static_cast<size_t>(2), server.recorded_requests().size());

  {
    std::lock_guard<std::mutex> lock(stall_mtx);
    release_stall = true;
    stall_cv.notify_all();
  }
  executor.Shutdown();
  session_manager.Shutdown();
  server.Stop();
}

TURBO_TEST(
    CurlMultiTransport_Loopback_301303MethodsCrossHostAuthAndZeroNegativeTimeouts) {
  LoopbackHttpServer target_server([](int client_fd,
                                      const RecordedHttpRequest& req) {
    const std::string auth_state =
        (req.headers.find("authorization") != req.headers.end()) ? "present"
                                                                 : "stripped";
    const std::string payload = req.method + "|" + req.body + "|" + auth_state;
    LoopbackHttpServer::SendAll(
        client_fd,
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: " +
            std::to_string(payload.size()) +
            "\r\n"
            "Connection: close\r\n"
            "\r\n" +
            payload);
  });

  LoopbackHttpServer server([&](int client_fd, const RecordedHttpRequest& req) {
    if (req.target == "/redir-301") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 301 Moved Permanently\r\n"
          "Location: /inspect\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.target == "/redir-303") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 303 See Other\r\n"
          "Location: /inspect\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.target == "/redir-cross-host") {
      // Redirect from 127.0.0.1:<port> to localhost:<target_port> (different host).
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: http://localhost:" +
              std::to_string(target_server.port()) +
              "/cross\r\n"
              "Content-Length: 0\r\n"
              "Connection: close\r\n"
              "\r\n");
    } else if (req.target == "/inspect") {
      const std::string payload = req.method + "|" + req.body;
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: " +
              std::to_string(payload.size()) +
              "\r\n"
              "Connection: close\r\n"
              "\r\n" +
              payload);
    } else if (req.target == "/delayed-ok") {
      std::this_thread::sleep_for(std::chrono::milliseconds(80));
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 2\r\n"
          "Connection: close\r\n"
          "\r\n"
          "ok");
    }
  });

  TurboSessionManager session_manager;
  TurboHttpExecutor executor(session_manager);

  const std::vector<uint8_t> body = {'a', 'b', 'c'};

  // 1. 301 & 303 for POST rewrite method to GET with empty body.
  {
    auto res301 = ExecuteSync(
        executor, CreateRequest("m-301-post", server.Url("/redir-301"), "POST",
                                {}, &body));
    ASSERT_TRUE(res301.error_code() == nullptr);
    ASSERT_EQ(std::vector<uint8_t>({'G', 'E', 'T', '|'}), *res301.body());

    auto res303 = ExecuteSync(
        executor, CreateRequest("m-303-post", server.Url("/redir-303"), "POST",
                                {}, &body));
    ASSERT_TRUE(res303.error_code() == nullptr);
    ASSERT_EQ(std::vector<uint8_t>({'G', 'E', 'T', '|'}), *res303.body());
  }

  // 2. 303 for PUT/PATCH/DELETE preserves original method via CURLOPT_CUSTOMREQUEST
  //    (documented libcurl behavior in linux-native-layer.md §2).
  for (const std::string& method :
       {std::string("PUT"), std::string("PATCH"), std::string("DELETE")}) {
    auto res = ExecuteSync(
        executor, CreateRequest("m-303-" + method, server.Url("/redir-303"),
                                method, {}, &body));
    ASSERT_TRUE(res.error_code() == nullptr);
    const std::string actual(res.body()->begin(), res.body()->end());
    ASSERT_TRUE(actual.rfind(method + "|", 0) == 0);
  }

  // 3. Cross-host redirect strips Authorization header by default (libcurl 7.58+).
  {
    auto res = ExecuteSync(
        executor, CreateRequest("cross-auth", server.Url("/redir-cross-host"),
                                "GET", {{"Authorization", "Bearer secret"}}));
    ASSERT_TRUE(res.error_code() == nullptr);
    const std::string actual(res.body()->begin(), res.body()->end());
    ASSERT_EQ(std::string("GET||stripped"), actual);
  }

  // 4. Zero / negative sendTimeoutMs and receiveTimeoutMs disable phase timers.
  for (int64_t zero_or_neg : {int64_t{0}, int64_t{-10}}) {
    TurboHttpRequest req("zero-neg-" + std::to_string(zero_or_neg),
                         server.Url("/delayed-ok"), "POST", {}, &body, nullptr,
                         &zero_or_neg, &zero_or_neg, true, false, nullptr);
    auto res = ExecuteSync(executor, req);
    ASSERT_TRUE(res.error_code() == nullptr);
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
  }

  executor.Shutdown();
  session_manager.Shutdown();
  server.Stop();
  target_server.Stop();
}

TURBO_TEST(
    CurlMultiTransport_Loopback_RealSendTimeoutTriggersOnStalledUpload) {
  // Minimal raw TCP listener that shrinks SO_RCVBUF and intentionally does NOT
  // drain incoming upload bytes so the client's TCP send buffer fills and
  // stalls during request body upload, triggering sendTimeout deterministically.
  int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_TRUE(listen_fd >= 0);

  int opt = 1;
  ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
  int small_rcvbuf = 4096;
  ::setsockopt(listen_fd, SOL_SOCKET, SO_RCVBUF, &small_rcvbuf,
               sizeof(small_rcvbuf));
  timeval accept_tv{};
  accept_tv.tv_sec = 5;
  accept_tv.tv_usec = 0;
  ::setsockopt(listen_fd, SOL_SOCKET, SO_RCVTIMEO, &accept_tv,
               sizeof(accept_tv));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  ASSERT_EQ(0, ::bind(listen_fd, reinterpret_cast<const sockaddr*>(&addr),
                      sizeof(addr)));
  socklen_t addr_len = sizeof(addr);
  ASSERT_EQ(0, ::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr),
                             &addr_len));
  const uint16_t port = ntohs(addr.sin_port);
  ASSERT_EQ(0, ::listen(listen_fd, 4));

  std::mutex stop_mtx;
  std::condition_variable stop_cv;
  bool stop_server = false;

  std::thread accept_thread([&]() {
    int client_fd = ::accept(listen_fd, nullptr, nullptr);
    if (client_fd >= 0) {
      int rcv = 4096;
      ::setsockopt(client_fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
      std::unique_lock<std::mutex> lock(stop_mtx);
      stop_cv.wait_for(lock, std::chrono::seconds(5),
                       [&] { return stop_server; });
      ::shutdown(client_fd, SHUT_RDWR);
      ::close(client_fd);
    }
    ::close(listen_fd);
  });

  // RAII guard ensures accept_thread is always woken and joined even if an
  // assertion throws early, avoiding std::terminate().
  struct AcceptThreadGuard {
    std::mutex& mtx;
    std::condition_variable& cv;
    bool& stop_flag;
    uint16_t port;
    std::thread& thread;
    ~AcceptThreadGuard() {
      {
        std::lock_guard<std::mutex> lock(mtx);
        stop_flag = true;
        cv.notify_all();
      }
      int wake_fd = ::socket(AF_INET, SOCK_STREAM, 0);
      if (wake_fd >= 0) {
        sockaddr_in wake_addr{};
        wake_addr.sin_family = AF_INET;
        wake_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        wake_addr.sin_port = htons(port);
        (void)::connect(wake_fd,
                        reinterpret_cast<const sockaddr*>(&wake_addr),
                        sizeof(wake_addr));
        ::close(wake_fd);
      }
      if (thread.joinable()) {
        thread.join();
      }
    }
  } accept_guard{stop_mtx, stop_cv, stop_server, port, accept_thread};

  TurboSessionManager session_manager;
  TurboHttpExecutor executor(session_manager);

  const std::vector<uint8_t> large_payload(8 * 1024 * 1024, 0x5A);
  const int64_t connect_ms = 5000;
  const int64_t send_ms = 150;
  const int64_t receive_ms = 5000;
  TurboHttpRequest req("real-send-timeout",
                       "http://127.0.0.1:" + std::to_string(port) + "/upload",
                       "POST", {}, &large_payload, &connect_ms, &receive_ms,
                       &send_ms, true, false, nullptr);

  auto res = ExecuteSync(executor, req);
  ASSERT_NE(nullptr, res.error_code());
  ASSERT_EQ(std::string(TurboErrorCodes::kSendTimeout), *res.error_code());

  executor.Shutdown();
  session_manager.Shutdown();
}

}  // namespace test
}  // namespace flutter_turbo_fetch
