#include "test/loopback_http_server.h"

#include "turbo_http_executor.h"
#include "winhttp_helpers.h"
#include "winhttp_transport.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "test/test_assertions.h"

namespace flutter_turbo_fetch {
namespace test {

namespace {

TurboHttpRequest CreateRequest(
    const std::string& request_id = "test-req",
    const std::string& url = "https://example.com/api",
    const std::string& method = "GET",
    const flutter::EncodableMap& headers = {},
    const std::vector<uint8_t>* body = nullptr,
    std::optional<int64_t> max_response_bytes = std::nullopt) {
  const int64_t timeout_ms = 5000;
  return TurboHttpRequest(
      request_id, url, method, headers, body, &timeout_ms, &timeout_ms,
      &timeout_ms, true, false,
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
    }
    cv.notify_one();
  });

  std::unique_lock<std::mutex> lock(mtx);
  bool finished = cv.wait_for(lock, std::chrono::seconds(15),
                              [&] { return result_opt.has_value(); });
  ASSERT_TRUE(finished);
  ASSERT_EQ(1, call_count.load());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
  ASSERT_FALSE(executor.has_active_request(request.request_id()));
  return std::move(*result_opt);
}

WinHttpTransport::ReadDataFn MakeSliceReader(
    const std::vector<uint8_t>& source,
    size_t max_chunk = (std::numeric_limits<size_t>::max)()) {
  size_t offset = 0;
  return [&source, max_chunk, offset](uint8_t* dst, DWORD max_len,
                                      DWORD* bytes_read) mutable -> bool {
    if (offset >= source.size()) {
      *bytes_read = 0;
      return true;
    }
    const size_t n = std::min<size_t>(
        {static_cast<size_t>(max_len), max_chunk, source.size() - offset});
    std::copy(source.begin() + offset, source.begin() + offset + n, dst);
    offset += n;
    *bytes_read = static_cast<DWORD>(n);
    return true;
  };
}

}  // namespace

TURBO_TEST(WinHttpHelpers_ClassifyWinHttpError_ClassifiesCanceledRequest) {
  ASSERT_EQ(std::string("cancel"),
            ClassifyWinHttpError(/*is_cancelled=*/true, ERROR_SUCCESS,
                                 RequestPhase::kReceiving));
  ASSERT_EQ(std::string("cancel"),
            ClassifyWinHttpError(/*is_cancelled=*/true, ERROR_INVALID_HANDLE,
                                 RequestPhase::kReceiving));
  ASSERT_EQ(std::string("cancel"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_OPERATION_CANCELLED,
                                 RequestPhase::kReceiving));
  // Uncancelled ERROR_INVALID_HANDLE indicates a handle contract violation
  // (e.g., configurator closed the handle) and must not be masked as cancel.
  ASSERT_EQ(std::string("unknown"),
            ClassifyWinHttpError(/*is_cancelled=*/false, ERROR_INVALID_HANDLE,
                                 RequestPhase::kReceiving));
}

TURBO_TEST(WinHttpHelpers_ClassifyWinHttpError_ClassifiesTimeoutsCorrectly) {
  // Connect timeout
  ASSERT_EQ(std::string("connectionTimeout"),
            ClassifyWinHttpError(/*is_cancelled=*/false, ERROR_WINHTTP_TIMEOUT,
                                 RequestPhase::kConnecting));

  // Send timeout
  ASSERT_EQ(std::string("sendTimeout"),
            ClassifyWinHttpError(/*is_cancelled=*/false, ERROR_WINHTTP_TIMEOUT,
                                 RequestPhase::kSendingBody));

  // Receive timeout
  ASSERT_EQ(std::string("receiveTimeout"),
            ClassifyWinHttpError(/*is_cancelled=*/false, ERROR_WINHTTP_TIMEOUT,
                                 RequestPhase::kReceiving));
}

TURBO_TEST(
    WinHttpHelpers_ClassifyWinHttpError_ClassifiesCertificateAndConnectionErrors) {
  // Certificate / TLS errors
  ASSERT_EQ(std::string("badCertificate"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_SECURE_FAILURE,
                                 RequestPhase::kConnecting));
  ASSERT_EQ(std::string("badCertificate"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED,
                                 RequestPhase::kConnecting));
  ASSERT_EQ(std::string("badCertificate"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 static_cast<DWORD>(SEC_E_UNTRUSTED_ROOT),
                                 RequestPhase::kConnecting));
  ASSERT_EQ(std::string("badCertificate"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 static_cast<DWORD>(SEC_E_CERT_EXPIRED),
                                 RequestPhase::kConnecting));

  // Connection errors
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_NAME_NOT_RESOLVED,
                                 RequestPhase::kConnecting));
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_CANNOT_CONNECT,
                                 RequestPhase::kConnecting));
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_CONNECTION_ERROR,
                                 RequestPhase::kReceiving));
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_INVALID_URL,
                                 RequestPhase::kConnecting));
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_UNRECOGNIZED_SCHEME,
                                 RequestPhase::kConnecting));
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_REDIRECT_FAILED,
                                 RequestPhase::kReceiving));
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_RESEND_REQUEST,
                                 RequestPhase::kReceiving));
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_SHUTDOWN,
                                 RequestPhase::kReceiving));
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_AUTO_PROXY_SERVICE_ERROR,
                                 RequestPhase::kConnecting));
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_AUTODETECTION_FAILED,
                                 RequestPhase::kConnecting));
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_UNABLE_TO_DOWNLOAD_SCRIPT,
                                 RequestPhase::kConnecting));
  ASSERT_EQ(std::string("connectionError"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_WINHTTP_BAD_AUTO_PROXY_SCRIPT,
                                 RequestPhase::kConnecting));

  // Unknown errors (including ERROR_INVALID_PARAMETER, which must not be
  // misclassified as connectionError)
  ASSERT_EQ(std::string("unknown"),
            ClassifyWinHttpError(/*is_cancelled=*/false,
                                 ERROR_INVALID_PARAMETER,
                                 RequestPhase::kConnecting));
  ASSERT_EQ(std::string("unknown"),
            ClassifyWinHttpError(/*is_cancelled=*/false, ERROR_INTERNAL_ERROR,
                                 RequestPhase::kReceiving));
}

TURBO_TEST(TurboHttpExecutor_Execute_InvalidUrl_ReturnsConnectionError) {
  TurboHttpExecutor executor;
  TurboHttpResponse response =
      ExecuteSync(executor, CreateRequest("req-invalid-url", "http://[::1"));

  ASSERT_NE(nullptr, response.error_code());
  ASSERT_EQ(std::string("connectionError"), *response.error_code());
  ASSERT_NE(nullptr, response.error_message());
}

TURBO_TEST(
    TurboHttpExecutor_Execute_InvalidHeaderCharacters_ReturnsConnectionErrorSafelyWithoutCrash) {
  TurboHttpExecutor executor;
  flutter::EncodableMap invalid_headers = {
      {flutter::EncodableValue("X-Invalid\r\nHeader"),
       flutter::EncodableValue("value\r\ninjection")},
  };

  TurboHttpResponse response = ExecuteSync(
      executor,
      CreateRequest("req-invalid-hdr", "https://example.com/api", "GET",
                    invalid_headers));

  ASSERT_NE(nullptr, response.error_code());
  ASSERT_EQ(std::string("connectionError"), *response.error_code());
}

TURBO_TEST(
    WinHttpHelpers_ParseRawHttpHeaders_NormalizesToLowercaseAndAggregatesMultiValues) {
  const std::wstring raw_headers =
      L"HTTP/2 201 Created\r\n"
      L"Content-Type: application/json\r\n"
      L"X-Custom: v1\r\n"
      L"x-custom: v2\r\n"
      L"Content-Length: 19\r\n\r\n";

  std::optional<int64_t> content_length;
  flutter::EncodableMap parsed =
      ParseRawHttpHeaders(raw_headers, &content_length);

  ASSERT_TRUE(content_length.has_value());
  ASSERT_EQ(19, *content_length);

  auto ct_it = parsed.find(flutter::EncodableValue("content-type"));
  ASSERT_TRUE(ct_it != parsed.end());
  const auto& ct_list = std::get<flutter::EncodableList>(ct_it->second);
  ASSERT_EQ(static_cast<size_t>(1), ct_list.size());
  ASSERT_EQ(std::string("application/json"), std::get<std::string>(ct_list[0]));

  auto xc_it = parsed.find(flutter::EncodableValue("x-custom"));
  ASSERT_TRUE(xc_it != parsed.end());
  const auto& xc_list = std::get<flutter::EncodableList>(xc_it->second);
  ASSERT_EQ(static_cast<size_t>(2), xc_list.size());
  ASSERT_EQ(std::string("v1"), std::get<std::string>(xc_list[0]));
  ASSERT_EQ(std::string("v2"), std::get<std::string>(xc_list[1]));
}

TURBO_TEST(
    WinHttpHelpers_ParseRawHttpHeaders_MalformedLinesAndInvalidContentLength_HandlesSafely) {
  const std::wstring raw_headers =
      L"HTTP/2 200 OK\r\n"
      L": missing-key\r\n"
      L"MalformedHeaderWithoutColon\r\n"
      L"   \r\n"
      L"Content-Length: not-a-number\r\n"
      L"X-Valid: ok\r\n\r\n";

  std::optional<int64_t> content_length;
  flutter::EncodableMap parsed =
      ParseRawHttpHeaders(raw_headers, &content_length);

  ASSERT_FALSE(content_length.has_value());
  auto valid_it = parsed.find(flutter::EncodableValue("x-valid"));
  ASSERT_TRUE(valid_it != parsed.end());
  const auto& val_list = std::get<flutter::EncodableList>(valid_it->second);
  ASSERT_EQ(static_cast<size_t>(1), val_list.size());
  ASSERT_EQ(std::string("ok"), std::get<std::string>(val_list[0]));
}

TURBO_TEST(
    TurboHttpExecutor_Execute_MaxResponseBytesNull_ReturnsFullBodyAndHeaders) {
  const std::vector<uint8_t> expected_bytes = {'t', 'u', 'r', 'b', 'o'};
  TurboHttpExecutor executor(
      [expected_bytes](const ValidatedWinHttpRequest& /*req*/,
                       RequestContext& /*ctx*/) -> TurboHttpResponse {
        TurboHttpResponse res;
        res.set_status_code(201);
        res.set_status_message("Created");
        flutter::EncodableMap headers = {
            {flutter::EncodableValue("x-custom"),
             flutter::EncodableValue(flutter::EncodableList{
                 flutter::EncodableValue("v1"),
                 flutter::EncodableValue("v2"),
             })},
        };
        res.set_headers(headers);
        res.set_body(expected_bytes);
        return res;
      });

  TurboHttpResponse response =
      ExecuteSync(executor, CreateRequest("req-ok", "https://example.com/api"));
  ASSERT_EQ(nullptr, response.error_code());
  ASSERT_NE(nullptr, response.status_code());
  ASSERT_EQ(201, *response.status_code());
  ASSERT_NE(nullptr, response.body());
  ASSERT_EQ(expected_bytes, *response.body());
}

TURBO_TEST(TurboHttpExecutor_Cancel_CancelsInFlightRequest) {
  std::mutex sync_mtx;
  std::condition_variable started_cv;
  std::condition_variable finish_cv;
  bool request_started = false;
  bool allow_finish = false;

  TurboHttpExecutor executor(
      [&](const ValidatedWinHttpRequest& /*req*/,
          RequestContext& ctx) -> TurboHttpResponse {
        {
          std::lock_guard<std::mutex> lock(sync_mtx);
          request_started = true;
        }
        started_cv.notify_one();

        {
          std::unique_lock<std::mutex> lock(sync_mtx);
          finish_cv.wait_for(lock, std::chrono::seconds(5),
                             [&] { return allow_finish || ctx.is_cancelled.load(); });
        }

        if (ctx.is_cancelled.load()) {
          TurboHttpResponse res;
          res.set_error_code("cancel");
          res.set_error_message("Request cancelled");
          return res;
        }
        TurboHttpResponse res;
        res.set_status_code(200);
        return res;
      });

  std::mutex res_mtx;
  std::condition_variable res_cv;
  std::optional<TurboHttpResponse> final_res;
  std::atomic<int> call_count{0};

  executor.Execute(CreateRequest("cancel-target"), [&](TurboHttpResponse res) {
    call_count.fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(res_mtx);
      final_res = std::move(res);
    }
    res_cv.notify_one();
  });

  {
    std::unique_lock<std::mutex> lock(sync_mtx);
    ASSERT_TRUE(started_cv.wait_for(lock, std::chrono::seconds(5),
                                    [&] { return request_started; }));
  }

  executor.Cancel("cancel-target");
  {
    std::lock_guard<std::mutex> lock(sync_mtx);
    allow_finish = true;
  }
  finish_cv.notify_all();

  std::unique_lock<std::mutex> res_lock(res_mtx);
  ASSERT_TRUE(res_cv.wait_for(res_lock, std::chrono::seconds(5),
                              [&] { return final_res.has_value(); }));
  ASSERT_NE(nullptr, final_res->error_code());
  ASSERT_EQ(std::string("cancel"), *final_res->error_code());
  ASSERT_EQ(1, call_count.load());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
  ASSERT_FALSE(executor.has_active_request("cancel-target"));
}

TURBO_TEST(
    TurboHttpExecutor_Cancel_ImmediatelyAfterExecute_CancelsSafelyAndInvokesCallbackExactlyOnce) {
  std::mutex sync_mtx;
  std::condition_variable finish_cv;
  bool allow_finish = false;

  TurboHttpExecutor executor(
      [&](const ValidatedWinHttpRequest& /*req*/,
          RequestContext& ctx) -> TurboHttpResponse {
        {
          std::unique_lock<std::mutex> lock(sync_mtx);
          finish_cv.wait_for(lock, std::chrono::seconds(5),
                             [&] { return allow_finish || ctx.is_cancelled.load(); });
        }

        if (ctx.is_cancelled.load()) {
          TurboHttpResponse res;
          res.set_error_code("cancel");
          res.set_error_message("Request cancelled immediately");
          return res;
        }
        TurboHttpResponse res;
        res.set_status_code(200);
        return res;
      });

  std::mutex res_mtx;
  std::condition_variable res_cv;
  std::optional<TurboHttpResponse> final_res;
  std::atomic<int> call_count{0};

  executor.Execute(CreateRequest("race-cancel"), [&](TurboHttpResponse res) {
    call_count.fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(res_mtx);
      final_res = std::move(res);
    }
    res_cv.notify_one();
  });

  // Cancel immediately right after Execute (testing race condition)
  executor.Cancel("race-cancel");

  {
    std::lock_guard<std::mutex> lock(sync_mtx);
    allow_finish = true;
  }
  finish_cv.notify_all();

  std::unique_lock<std::mutex> res_lock(res_mtx);
  ASSERT_TRUE(res_cv.wait_for(res_lock, std::chrono::seconds(5),
                              [&] { return final_res.has_value(); }));
  ASSERT_NE(nullptr, final_res->error_code());
  ASSERT_EQ(std::string("cancel"), *final_res->error_code());
  ASSERT_EQ(1, call_count.load());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

TURBO_TEST(
    TurboHttpExecutor_Shutdown_CancelsInFlightRequestsAndCleansUpActiveRequests) {
  std::mutex sync_mtx;
  std::condition_variable started_cv;
  std::condition_variable finish_cv;
  bool request_started = false;
  bool allow_finish = false;

  TurboHttpExecutor executor(
      [&](const ValidatedWinHttpRequest& /*req*/,
          RequestContext& ctx) -> TurboHttpResponse {
        {
          std::lock_guard<std::mutex> lock(sync_mtx);
          request_started = true;
        }
        started_cv.notify_one();

        {
          std::unique_lock<std::mutex> lock(sync_mtx);
          finish_cv.wait_for(lock, std::chrono::seconds(5),
                             [&] { return allow_finish || ctx.is_cancelled.load(); });
        }

        if (ctx.is_cancelled.load()) {
          TurboHttpResponse res;
          res.set_error_code("cancel");
          res.set_error_message("Request cancelled by shutdown");
          return res;
        }
        TurboHttpResponse res;
        res.set_status_code(200);
        return res;
      });

  std::mutex res_mtx;
  std::condition_variable res_cv;
  std::optional<TurboHttpResponse> final_res;
  std::atomic<int> call_count{0};

  executor.Execute(CreateRequest("shutdown-target"), [&](TurboHttpResponse res) {
    call_count.fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(res_mtx);
      final_res = std::move(res);
    }
    res_cv.notify_one();
  });

  {
    std::unique_lock<std::mutex> lock(sync_mtx);
    ASSERT_TRUE(started_cv.wait_for(lock, std::chrono::seconds(5),
                                    [&] { return request_started; }));
  }

  // Shutdown cancels all in-flight requests and cleans up threadpool
  executor.Shutdown();

  {
    std::lock_guard<std::mutex> lock(sync_mtx);
    allow_finish = true;
  }
  finish_cv.notify_all();

  std::unique_lock<std::mutex> res_lock(res_mtx);
  ASSERT_TRUE(res_cv.wait_for(res_lock, std::chrono::seconds(5),
                              [&] { return final_res.has_value(); }));
  ASSERT_NE(nullptr, final_res->error_code());
  ASSERT_EQ(std::string("cancel"), *final_res->error_code());
  ASSERT_EQ(1, call_count.load());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

TURBO_TEST(RequestContext_SetRequestHandle_AfterCancel_ClosesHandleImmediately) {
  RequestContext ctx;
  ctx.is_cancelled = true;

  HINTERNET test_handle = WinHttpOpen(
      L"flutter_turbo_fetch_test/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  ASSERT_NE(nullptr, test_handle);

  // When context was already cancelled, SetRequestHandle must close the handle and return false
  bool accepted = ctx.SetRequestHandle(test_handle);
  ASSERT_FALSE(accepted);
  ASSERT_EQ(nullptr, ctx.h_request);
}

TURBO_TEST(TurboHttpExecutor_Execute_PostWithRequestBody_TransmitsPayloadCorrectly) {
  const std::vector<uint8_t> payload = {'p', 'o', 's', 't', '_', 'o', 'k'};
  std::vector<uint8_t> captured_body;

  TurboHttpExecutor executor(
      [&](const ValidatedWinHttpRequest& req,
          RequestContext& /*ctx*/) -> TurboHttpResponse {
        ASSERT_EQ(std::string("POST"), req.method);
        if (req.body.has_value()) {
          captured_body = *req.body;
        }
        TurboHttpResponse res;
        res.set_status_code(200);
        res.set_body(payload);
        return res;
      });

  TurboHttpResponse response = ExecuteSync(
      executor, CreateRequest("req-post", "https://example.com/api", "POST", {}, &payload));

  ASSERT_EQ(nullptr, response.error_code());
  ASSERT_NE(nullptr, response.status_code());
  ASSERT_EQ(200, *response.status_code());
  ASSERT_EQ(payload, captured_body);
  ASSERT_NE(nullptr, response.body());
  ASSERT_EQ(payload, *response.body());
}

TURBO_TEST(TurboHttpExecutor_Execute_PostWithNullBody_HandlesSafelyWithoutCrash) {
  bool executed = false;

  TurboHttpExecutor executor(
      [&](const ValidatedWinHttpRequest& req,
          RequestContext& /*ctx*/) -> TurboHttpResponse {
        ASSERT_EQ(std::string("POST"), req.method);
        ASSERT_FALSE(req.body.has_value());
        executed = true;

        TurboHttpResponse res;
        res.set_status_code(204);
        res.set_status_message("No Content");
        res.set_body(std::vector<uint8_t>{});
        return res;
      });

  TurboHttpResponse response = ExecuteSync(
      executor, CreateRequest("req-post-null", "https://example.com/api", "POST", {}, nullptr));

  ASSERT_TRUE(executed);
  ASSERT_EQ(nullptr, response.error_code());
  ASSERT_NE(nullptr, response.status_code());
  ASSERT_EQ(204, *response.status_code());
  ASSERT_NE(nullptr, response.body());
  ASSERT_TRUE(response.body()->empty());
}

TURBO_TEST(TurboHttpExecutor_Execute_EmptyResponseBody_ReturnsEmptyBodySafely) {
  TurboHttpExecutor executor(
      [](const ValidatedWinHttpRequest& /*req*/,
         RequestContext& /*ctx*/) -> TurboHttpResponse {
        TurboHttpResponse res;
        res.set_status_code(200);
        res.set_body(std::vector<uint8_t>{});
        return res;
      });

  TurboHttpResponse response =
      ExecuteSync(executor, CreateRequest("req-empty", "https://example.com/api"));

  ASSERT_EQ(nullptr, response.error_code());
  ASSERT_NE(nullptr, response.status_code());
  ASSERT_EQ(200, *response.status_code());
  ASSERT_NE(nullptr, response.body());
  ASSERT_TRUE(response.body()->empty());
}

TURBO_TEST(
    WinHttpTransport_WriteAllRequestBody_HandlesPartialWritesAndCompletes) {
  std::vector<uint8_t> body(100);
  for (size_t i = 0; i < body.size(); ++i) {
    body[i] = static_cast<uint8_t>(i & 0xff);
  }

  RequestContext ctx;
  std::vector<uint8_t> received;
  const std::vector<DWORD> chunk_limits = {30, 40, 30};
  size_t call_index = 0;
  DWORD win32_err = ERROR_SUCCESS;

  bool ok = WinHttpTransport::WriteAllRequestBody(
      body, ctx,
      [&](const uint8_t* data, DWORD len, DWORD* bytes_written) -> bool {
        ASSERT_TRUE(call_index < chunk_limits.size());
        DWORD to_take =
            (len < chunk_limits[call_index]) ? len : chunk_limits[call_index];
        received.insert(received.end(), data, data + to_take);
        *bytes_written = to_take;
        ++call_index;
        return true;
      },
      &win32_err);

  ASSERT_TRUE(ok);
  ASSERT_EQ(static_cast<size_t>(3), call_index);
  ASSERT_EQ(body, received);
}

TURBO_TEST(
    WinHttpTransport_WriteAllRequestBody_StopsOnCancelBetweenChunks) {
  const std::vector<uint8_t> body(64, 0xAB);
  RequestContext ctx;
  int call_count = 0;
  DWORD win32_err = ERROR_SUCCESS;

  bool ok = WinHttpTransport::WriteAllRequestBody(
      body, ctx,
      [&](const uint8_t* /*data*/, DWORD /*len*/,
          DWORD* bytes_written) -> bool {
        ++call_count;
        *bytes_written = 16;
        ctx.is_cancelled = true;
        return true;
      },
      &win32_err);

  ASSERT_FALSE(ok);
  ASSERT_EQ(1, call_count);
  ASSERT_EQ(static_cast<DWORD>(ERROR_WINHTTP_OPERATION_CANCELLED), win32_err);
}

TURBO_TEST(
    WinHttpTransport_WriteAllRequestBody_StopsOnZeroByteWriteProgress) {
  const std::vector<uint8_t> body(32, 0xCD);
  RequestContext ctx;
  int call_count = 0;
  DWORD win32_err = ERROR_SUCCESS;

  bool ok = WinHttpTransport::WriteAllRequestBody(
      body, ctx,
      [&](const uint8_t* /*data*/, DWORD /*len*/,
          DWORD* bytes_written) -> bool {
        ++call_count;
        *bytes_written = 0;
        return true;
      },
      &win32_err);

  ASSERT_FALSE(ok);
  ASSERT_EQ(1, call_count);
  ASSERT_EQ(static_cast<DWORD>(ERROR_WINHTTP_CONNECTION_ERROR), win32_err);
}

TURBO_TEST(
    WinHttpTransport_ReadResponseBodyDirect_ReadsKnownUnknownAndExpandedLengths) {
  RequestContext ctx;

  // 1. Known Content-Length read in multiple chunks
  {
    const std::vector<uint8_t> source(256, 0x5A);
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/256, /*max_response_bytes=*/std::nullopt, ctx,
        MakeSliceReader(source, /*max_chunk=*/64));

    ASSERT_TRUE(result.ok);
    ASSERT_EQ(source, result.body);
  }

  // 2. Unknown Content-Length (chunked / HTTP/2 streaming) triggering growth
  {
    const std::vector<uint8_t> source(150000, 0x3C);
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/std::nullopt, /*max_response_bytes=*/std::nullopt,
        ctx, MakeSliceReader(source, /*max_chunk=*/40000));

    ASSERT_TRUE(result.ok);
    ASSERT_EQ(source, result.body);
  }

  // 3. Body larger than Content-Length (e.g., transparent gzip decompression)
  {
    const std::vector<uint8_t> source(1024, 0x7E);
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/128, /*max_response_bytes=*/2048, ctx,
        MakeSliceReader(source, /*max_chunk=*/256));

    ASSERT_TRUE(result.ok);
    ASSERT_EQ(source, result.body);
  }
}

TURBO_TEST(
    WinHttpTransport_ReadResponseBodyDirect_EnforcesMaxResponseBytesAndBoundary) {
  RequestContext ctx;

  // 1. Content-Length exceeds maxResponseBytes: read_fn must never be called
  {
    int read_calls = 0;
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/100, /*max_response_bytes=*/64, ctx,
        [&](uint8_t* /*dst*/, DWORD /*max_len*/,
            DWORD* bytes_read) -> bool {
          ++read_calls;
          *bytes_read = 0;
          return true;
        });

    ASSERT_FALSE(result.ok);
    ASSERT_EQ(0, read_calls);
    ASSERT_EQ(std::string("maxResponseBytesExceeded"), result.error_code);
    ASSERT_TRUE(result.body.empty());
  }

  // 2. Exact boundary succeeds
  {
    const std::vector<uint8_t> source(64, 0x11);
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/std::nullopt, /*max_response_bytes=*/64, ctx,
        MakeSliceReader(source));

    ASSERT_TRUE(result.ok);
    ASSERT_EQ(source, result.body);
  }

  // 3. Exceeding by 1 byte aborts immediately and clears body
  {
    const std::vector<uint8_t> source(65, 0x22);
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/std::nullopt, /*max_response_bytes=*/64, ctx,
        MakeSliceReader(source));

    ASSERT_FALSE(result.ok);
    ASSERT_EQ(std::string("maxResponseBytesExceeded"), result.error_code);
    ASSERT_TRUE(result.body.empty());
  }

  // 4. Empty body with maxResponseBytes == 0 succeeds
  {
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/0, /*max_response_bytes=*/0, ctx,
        [](uint8_t* /*dst*/, DWORD /*max_len*/, DWORD* bytes_read) -> bool {
          *bytes_read = 0;
          return true;
        });

    ASSERT_TRUE(result.ok);
    ASSERT_TRUE(result.body.empty());
  }

  // 5. 1-byte body with maxResponseBytes == 0 fails
  {
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/std::nullopt, /*max_response_bytes=*/0, ctx,
        [](uint8_t* dst, DWORD max_len, DWORD* bytes_read) -> bool {
          ASSERT_TRUE(max_len >= 1);
          dst[0] = 0xFF;
          *bytes_read = 1;
          return true;
        });

    ASSERT_FALSE(result.ok);
    ASSERT_EQ(std::string("maxResponseBytesExceeded"), result.error_code);
    ASSERT_TRUE(result.body.empty());
  }

  // 6. INT64_MAX boundary succeeds without overflow
  {
    const std::vector<uint8_t> source(64, 0x33);
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/64, /*max_response_bytes=*/INT64_MAX, ctx,
        MakeSliceReader(source));

    ASSERT_TRUE(result.ok);
    ASSERT_EQ(source, result.body);
  }
}

TURBO_TEST(WinHttpTransport_ReadResponseBodyDirect_CancelsMidStream) {
  RequestContext ctx;
  int read_calls = 0;

  ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
      /*content_length=*/std::nullopt, /*max_response_bytes=*/std::nullopt, ctx,
      [&](uint8_t* dst, DWORD max_len, DWORD* bytes_read) -> bool {
        ++read_calls;
        DWORD n = (max_len < 32) ? max_len : 32;
        std::fill(dst, dst + n, static_cast<uint8_t>(0xEE));
        *bytes_read = n;
        ctx.is_cancelled = true;
        return true;
      });

  ASSERT_FALSE(result.ok);
  ASSERT_EQ(1, read_calls);
  ASSERT_EQ(std::string("cancel"), result.error_code);
}

TURBO_TEST(
    WinHttpHelpers_ParseRawHttpHeaders_HandlesWhitespaceColonsAndContentLengthEdgeCases) {
  const std::wstring raw_headers =
      L"HTTP/2 200 OK\r\n"
      L"  Date :  Thu, 26 Nov 2026 11:00:00 GMT  \r\n"
      L"X-Empty:   \r\n"
      L"Set-Cookie: a=1\r\n"
      L"set-cookie: b=2\r\n"
      L"Content-Length: 123abc\r\n\r\n";

  std::optional<int64_t> content_length;
  flutter::EncodableMap parsed =
      ParseRawHttpHeaders(raw_headers, &content_length);

  // Trailing garbage in Content-Length must be rejected
  ASSERT_FALSE(content_length.has_value());

  auto date_it = parsed.find(flutter::EncodableValue("date"));
  ASSERT_TRUE(date_it != parsed.end());
  const auto& date_list = std::get<flutter::EncodableList>(date_it->second);
  ASSERT_EQ(static_cast<size_t>(1), date_list.size());
  ASSERT_EQ(std::string("Thu, 26 Nov 2026 11:00:00 GMT"),
            std::get<std::string>(date_list[0]));

  auto empty_it = parsed.find(flutter::EncodableValue("x-empty"));
  ASSERT_TRUE(empty_it != parsed.end());
  const auto& empty_list = std::get<flutter::EncodableList>(empty_it->second);
  ASSERT_EQ(static_cast<size_t>(1), empty_list.size());
  ASSERT_EQ(std::string(""), std::get<std::string>(empty_list[0]));

  auto cookie_it = parsed.find(flutter::EncodableValue("set-cookie"));
  ASSERT_TRUE(cookie_it != parsed.end());
  const auto& cookie_list = std::get<flutter::EncodableList>(cookie_it->second);
  ASSERT_EQ(static_cast<size_t>(2), cookie_list.size());
  ASSERT_EQ(std::string("a=1"), std::get<std::string>(cookie_list[0]));
  ASSERT_EQ(std::string("b=2"), std::get<std::string>(cookie_list[1]));

  // Negative and overflowing Content-Length must be ignored
  std::optional<int64_t> neg_len;
  ParseRawHttpHeaders(L"HTTP/2 200 OK\r\nContent-Length: -5\r\n\r\n", &neg_len);
  ASSERT_FALSE(neg_len.has_value());

  std::optional<int64_t> overflow_len;
  ParseRawHttpHeaders(
      L"HTTP/2 200 OK\r\nContent-Length: 999999999999999999999999\r\n\r\n",
      &overflow_len);
  ASSERT_FALSE(overflow_len.has_value());
}

TURBO_TEST(
    WinHttpHelpers_ParseRawHttpHeaders_HandlesAsciiAndNonAsciiHeaderValues) {
  // Pure ASCII headers (exercises ASCII fast path)
  {
    const std::wstring ascii_raw =
        L"HTTP/2 200 OK\r\nX-Ascii: hello-world-123\r\n\r\n";
    std::optional<int64_t> content_length;
    flutter::EncodableMap parsed =
        ParseRawHttpHeaders(ascii_raw, &content_length);
    auto it = parsed.find(flutter::EncodableValue("x-ascii"));
    ASSERT_TRUE(it != parsed.end());
    const auto& list = std::get<flutter::EncodableList>(it->second);
    ASSERT_EQ(static_cast<size_t>(1), list.size());
    ASSERT_EQ(std::string("hello-world-123"), std::get<std::string>(list[0]));
  }

  // Non-ASCII UTF-16 header value (exercises WideCharToMultiByte fallback)
  {
    const std::wstring unicode_raw =
        L"HTTP/2 200 OK\r\nX-Unicode: caf\u00E9-\u30C6\u30B9\u30C8\r\n\r\n";
    std::optional<int64_t> content_length;
    flutter::EncodableMap parsed =
        ParseRawHttpHeaders(unicode_raw, &content_length);
    auto it = parsed.find(flutter::EncodableValue("x-unicode"));
    ASSERT_TRUE(it != parsed.end());
    const auto& list = std::get<flutter::EncodableList>(it->second);
    ASSERT_EQ(static_cast<size_t>(1), list.size());
    ASSERT_EQ(std::string("caf\xC3\xA9-\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88"),
              std::get<std::string>(list[0]));
  }
}

TURBO_TEST(
    TurboHttpExecutor_Execute_HandlesNonAsciiUrlAndRejectsNonAsciiHeaderValue) {
  TurboHttpExecutor executor(
      [](const ValidatedWinHttpRequest& /*req*/,
         RequestContext& /*ctx*/) -> TurboHttpResponse {
        TurboHttpResponse res;
        res.set_status_code(200);
        res.set_body(std::vector<uint8_t>{});
        return res;
      });

  // Non-ASCII characters in URL query are allowed if free of control/space.
  TurboHttpResponse ok_response = ExecuteSync(
      executor,
      CreateRequest(
          "req-unicode-url",
          "https://example.com/search?q=\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88",
          "GET", {}));
  ASSERT_EQ(nullptr, ok_response.error_code());
  ASSERT_NE(nullptr, ok_response.status_code());
  ASSERT_EQ(200, *ok_response.status_code());

  // Non-ASCII characters in request header values must be rejected.
  flutter::EncodableMap non_ascii_headers = {
      {flutter::EncodableValue("X-Label"),
       flutter::EncodableValue("caf\xC3\xA9-\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88")},
  };
  TurboHttpResponse rejected_response = ExecuteSync(
      executor,
      CreateRequest("req-unicode-hdr", "https://example.com/search", "GET",
                    non_ascii_headers));
  ASSERT_NE(nullptr, rejected_response.error_code());
  ASSERT_EQ(std::string("connectionError"), *rejected_response.error_code());
}

TURBO_TEST(
    TurboHttpExecutor_Execute_ConcurrentRequests_CompleteSafelyWithZeroActiveLeft) {
  constexpr int kConcurrency = 16;
  TurboHttpExecutor executor(
      [](const ValidatedWinHttpRequest& req,
         RequestContext& /*ctx*/) -> TurboHttpResponse {
        TurboHttpResponse res;
        res.set_status_code(200);
        res.set_body(std::vector<uint8_t>(req.request_id.begin(),
                                          req.request_id.end()));
        return res;
      });

  std::mutex mtx;
  std::condition_variable cv;
  int completed = 0;

  for (int i = 0; i < kConcurrency; ++i) {
    const std::string req_id = "concurrent-" + std::to_string(i);
    executor.Execute(
        CreateRequest(req_id, "https://example.com/item/" + std::to_string(i)),
        [&](TurboHttpResponse res) {
          ASSERT_EQ(nullptr, res.error_code());
          ASSERT_NE(nullptr, res.status_code());
          ASSERT_EQ(200, *res.status_code());
          {
            std::lock_guard<std::mutex> lock(mtx);
            ++completed;
          }
          cv.notify_one();
        });
  }

  std::unique_lock<std::mutex> lock(mtx);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                          [&] { return completed == kConcurrency; }));
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

TURBO_TEST(
    TurboHttpExecutor_Execute_AfterShutdown_ReturnsCancelImmediately) {
  TurboHttpExecutor executor;
  executor.Shutdown();

  TurboHttpResponse response =
      ExecuteSync(executor, CreateRequest("req-after-shutdown"));
  ASSERT_NE(nullptr, response.error_code());
  ASSERT_EQ(std::string("cancel"), *response.error_code());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

TURBO_TEST(
    TurboHttpExecutor_ExecuteAndShutdown_ConcurrentStress_CompletesSafely) {
  constexpr int kRequests = 32;
  TurboHttpExecutor executor(
      [](const ValidatedWinHttpRequest& /*req*/,
         RequestContext& ctx) -> TurboHttpResponse {
        if (ctx.is_cancelled.load()) {
          TurboHttpResponse res;
          res.set_error_code("cancel");
          res.set_error_message("Cancelled");
          return res;
        }
        TurboHttpResponse res;
        res.set_status_code(200);
        return res;
      });

  std::mutex mtx;
  std::condition_variable cv;
  int completed = 0;

  std::thread shutdown_thread([&]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    executor.Shutdown();
  });

  for (int i = 0; i < kRequests; ++i) {
    executor.Execute(
        CreateRequest("stress-" + std::to_string(i)),
        [&](TurboHttpResponse /*res*/) {
          {
            std::lock_guard<std::mutex> lock(mtx);
            ++completed;
          }
          cv.notify_one();
        });
  }

  shutdown_thread.join();

  std::unique_lock<std::mutex> lock(mtx);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                          [&] { return completed == kRequests; }));
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

TURBO_TEST(
    TurboHttpExecutor_DuplicateRequestId_OldCompletionDoesNotEraseNewEntry) {
  std::mutex sync_mtx;
  std::condition_variable cv;
  int started_count = 0;
  bool release_first = false;
  bool release_second = false;

  TurboHttpExecutor executor(
      [&](const ValidatedWinHttpRequest& /*req*/,
          RequestContext& /*ctx*/) -> TurboHttpResponse {
        int my_index = 0;
        {
          std::lock_guard<std::mutex> lock(sync_mtx);
          my_index = ++started_count;
        }
        cv.notify_all();

        std::unique_lock<std::mutex> lock(sync_mtx);
        if (my_index == 1) {
          cv.wait_for(lock, std::chrono::seconds(5),
                      [&] { return release_first; });
        } else {
          cv.wait_for(lock, std::chrono::seconds(5),
                      [&] { return release_second; });
        }

        TurboHttpResponse res;
        res.set_status_code(200);
        return res;
      });

  std::mutex done_mtx;
  std::condition_variable done_cv;
  int done_count = 0;

  // Dispatch first request with duplicate ID
  executor.Execute(CreateRequest("dup-id"), [&](TurboHttpResponse /*res*/) {
    {
      std::lock_guard<std::mutex> lock(done_mtx);
      ++done_count;
    }
    done_cv.notify_all();
  });

  {
    std::unique_lock<std::mutex> lock(sync_mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return started_count == 1; }));
  }

  // Dispatch second request with the same ID while first is still in flight
  executor.Execute(CreateRequest("dup-id"), [&](TurboHttpResponse /*res*/) {
    {
      std::lock_guard<std::mutex> lock(done_mtx);
      ++done_count;
    }
    done_cv.notify_all();
  });

  {
    std::unique_lock<std::mutex> lock(sync_mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return started_count == 2; }));
    release_first = true;
  }
  cv.notify_all();

  // Wait for first request to complete; second request's entry must remain active
  {
    std::unique_lock<std::mutex> lock(done_mtx);
    ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(5),
                                 [&] { return done_count == 1; }));
  }
  ASSERT_TRUE(executor.has_active_request("dup-id"));

  // Release second request and verify clean completion
  {
    std::lock_guard<std::mutex> lock(sync_mtx);
    release_second = true;
  }
  cv.notify_all();

  {
    std::unique_lock<std::mutex> lock(done_mtx);
    ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(5),
                                 [&] { return done_count == 2; }));
  }
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

TURBO_TEST(
    WinHttpTransport_ReadResponseBodyDirect_AbortsOnOverflowingBytesRead) {
  RequestContext ctx;
  ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
      /*content_length=*/std::nullopt, /*max_response_bytes=*/std::nullopt, ctx,
      [](uint8_t* /*dst*/, DWORD max_len, DWORD* bytes_read) -> bool {
        *bytes_read = max_len + 1;
        return true;
      });

  ASSERT_FALSE(result.ok);
  ASSERT_TRUE(result.body.empty());
  ASSERT_EQ(std::string("unknown"), result.error_code);
}

TURBO_TEST(WinHttpHelpers_ValidateWinHttpRequest_NormalizesValidRequest) {
  const std::vector<uint8_t> payload = {'h', 'i'};
  flutter::EncodableMap headers = {
      {flutter::EncodableValue("X-Token"), flutter::EncodableValue("abc123")},
  };
  const int64_t connect_ms = 1000;
  const int64_t send_ms = 2000;
  const int64_t recv_ms = 3000;
  const int64_t max_bytes = 4096;
  TurboHttpRequest request("req-validate", "https://example.com:8443/v1?k=v",
                           "POST", headers, &payload, &connect_ms, &recv_ms,
                           &send_ms, false, true, &max_bytes);

  ValidatedWinHttpRequest validated;
  std::string error_message;
  ASSERT_TRUE(ValidateWinHttpRequest(request, &validated, &error_message));
  ASSERT_EQ(std::string("req-validate"), validated.request_id);
  ASSERT_EQ(std::string("POST"), validated.method);
  ASSERT_TRUE(validated.parsed_url.is_https);
  ASSERT_EQ(static_cast<INTERNET_PORT>(8443), validated.parsed_url.port);
  ASSERT_TRUE(validated.parsed_url.host == L"example.com");
  ASSERT_TRUE(validated.parsed_url.path_and_query == L"/v1?k=v");
  ASSERT_TRUE(validated.formatted_headers == L"X-Token: abc123\r\n");
  ASSERT_TRUE(validated.body.has_value());
  ASSERT_EQ(payload, *validated.body);
  ASSERT_TRUE(validated.connect_timeout_ms.has_value());
  ASSERT_EQ(1000, *validated.connect_timeout_ms);
  ASSERT_TRUE(validated.send_timeout_ms.has_value());
  ASSERT_EQ(2000, *validated.send_timeout_ms);
  ASSERT_TRUE(validated.receive_timeout_ms.has_value());
  ASSERT_EQ(3000, *validated.receive_timeout_ms);
  ASSERT_TRUE(validated.max_response_bytes.has_value());
  ASSERT_EQ(4096, *validated.max_response_bytes);
  ASSERT_FALSE(validated.follow_redirects);
  ASSERT_TRUE(validated.allow_bad_certificates);
}

TURBO_TEST(WinHttpHelpers_ValidateWinHttpRequest_RejectsInvalidUrlAndHeaders) {
  ValidatedWinHttpRequest validated;
  std::string error_message;

  // Unsupported scheme
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-ftp", "ftp://example.com/file"), &validated,
      &error_message));
  ASSERT_FALSE(error_message.empty());

  // Malformed header name
  flutter::EncodableMap bad_headers = {
      {flutter::EncodableValue("Bad Header"), flutter::EncodableValue("v")},
  };
  error_message.clear();
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-bad-hdr", "https://example.com/", "GET", bad_headers),
      &validated, &error_message));
  ASSERT_FALSE(error_message.empty());

  // Non-ASCII header name must be rejected
  flutter::EncodableMap non_ascii_name = {
      {flutter::EncodableValue("X-\xC3\xA9"), flutter::EncodableValue("v")},
  };
  error_message.clear();
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-non-ascii-name", "https://example.com/", "GET",
                    non_ascii_name),
      &validated, &error_message));

  // Non-ASCII header value containing CRLF injection must still be rejected
  flutter::EncodableMap non_ascii_crlf = {
      {flutter::EncodableValue("X-Label"),
       flutter::EncodableValue("caf\xC3\xA9\r\nInjected: 1")},
  };
  error_message.clear();
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-non-ascii-crlf", "https://example.com/", "GET",
                    non_ascii_crlf),
      &validated, &error_message));
}

TURBO_TEST(
    WinHttpHelpers_ValidateWinHttpRequest_HandlesLongUrlAndEmptyOrTabHeaders) {
  // URL exceeding 512 chars exercises heap fallback in ParseRequestUrl
  const std::string long_query(600, 'a');
  const std::string long_url = "https://example.com/path?q=" + long_query;
  flutter::EncodableMap headers = {
      {flutter::EncodableValue("X-Ascii"), flutter::EncodableValue("plain")},
      {flutter::EncodableValue("X-Tab"), flutter::EncodableValue("a\tb")},
      {flutter::EncodableValue("X-Empty"), flutter::EncodableValue("")},
  };

  ValidatedWinHttpRequest validated;
  std::string error_message;
  ASSERT_TRUE(ValidateWinHttpRequest(
      CreateRequest("req-long-mixed", long_url, "GET", headers), &validated,
      &error_message));
  ASSERT_TRUE(validated.parsed_url.host == L"example.com");
  ASSERT_TRUE(validated.parsed_url.path_and_query ==
              L"/path?q=" + std::wstring(600, L'a'));
  ASSERT_TRUE(validated.formatted_headers.find(L"X-Ascii: plain\r\n") !=
              std::wstring::npos);
  ASSERT_TRUE(validated.formatted_headers.find(L"X-Tab: a\tb\r\n") !=
              std::wstring::npos);
  ASSERT_TRUE(validated.formatted_headers.find(L"X-Empty: \r\n") !=
              std::wstring::npos);
}

TURBO_TEST(
    WinHttpHelpers_ParseRawHttpHeaders_HandlesZeroContentLengthAndNoTrailingCrlf) {
  const std::wstring raw_headers =
      L"HTTP/2 200 OK\r\n"
      L"Content-Length:   0  \r\n"
      L"X-Final: tail-without-crlf";

  std::optional<int64_t> content_length;
  flutter::EncodableMap parsed =
      ParseRawHttpHeaders(raw_headers, &content_length);

  ASSERT_TRUE(content_length.has_value());
  ASSERT_EQ(0, *content_length);
  auto it = parsed.find(flutter::EncodableValue("x-final"));
  ASSERT_TRUE(it != parsed.end());
  const auto& list = std::get<flutter::EncodableList>(it->second);
  ASSERT_EQ(static_cast<size_t>(1), list.size());
  ASSERT_EQ(std::string("tail-without-crlf"), std::get<std::string>(list[0]));
}

TURBO_TEST(
    WinHttpTransport_ReadResponseBodyDirect_HandlesSmallUnknownAndLargeKnownLengths) {
  RequestContext ctx;

  // 1. Small unknown-length body (< 8 KiB initial size)
  {
    const std::vector<uint8_t> source(500, 0x41);
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/std::nullopt, /*max_response_bytes=*/std::nullopt,
        ctx, MakeSliceReader(source, /*max_chunk=*/200));
    ASSERT_TRUE(result.ok);
    ASSERT_EQ(source, result.body);
  }

  // 2. Exact 8 KiB boundary with unknown Content-Length
  {
    const std::vector<uint8_t> source(8192, 0x42);
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/std::nullopt, /*max_response_bytes=*/std::nullopt,
        ctx, MakeSliceReader(source, /*max_chunk=*/4096));
    ASSERT_TRUE(result.ok);
    ASSERT_EQ(source, result.body);
  }

  // 3. Large known Content-Length (> 64 KiB chunk) read across multiple chunks
  {
    const std::vector<uint8_t> source(256 * 1024 + 123, 0x43);
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/static_cast<int64_t>(source.size()),
        /*max_response_bytes=*/std::nullopt, ctx,
        MakeSliceReader(source, /*max_chunk=*/32768));
    ASSERT_TRUE(result.ok);
    ASSERT_EQ(source, result.body);
  }

  // 4. Mid-stream read error clears partially read body
  {
    int calls = 0;
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/1024 * 1024, /*max_response_bytes=*/std::nullopt,
        ctx, [&](uint8_t* dst, DWORD max_len, DWORD* bytes_read) -> bool {
          ++calls;
          if (calls == 1) {
            DWORD n = std::min<DWORD>(max_len, 1024);
            std::fill(dst, dst + n, static_cast<uint8_t>(0x55));
            *bytes_read = n;
            return true;
          }
          return false;
        });
    ASSERT_FALSE(result.ok);
    ASSERT_TRUE(result.body.empty());
    ASSERT_EQ(static_cast<size_t>(0), result.body.capacity());
  }
}

TURBO_TEST(
    WinHttpHelpers_ValidateWinHttpRequest_RejectsInvalidMethodAndControlCharsInUrl) {
  ValidatedWinHttpRequest validated;
  std::string error_message;

  // Empty, whitespace, CRLF, and non-ASCII HTTP methods must be rejected
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-empty-method", "https://example.com/", ""), &validated,
      &error_message));
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-space-method", "https://example.com/", "GET /"),
      &validated, &error_message));
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-crlf-method", "https://example.com/", "GET\r\nX"),
      &validated, &error_message));
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-nonascii-method", "https://example.com/", "G\xC3\xA9T"),
      &validated, &error_message));

  // Valid custom RFC token method must be accepted
  ASSERT_TRUE(ValidateWinHttpRequest(
      CreateRequest("req-custom-method", "https://example.com/", "M-SEARCH"),
      &validated, &error_message));
  ASSERT_EQ(std::string("M-SEARCH"), validated.method);

  // URL containing NUL byte or CRLF control characters must be rejected
  const std::string nul_url("https://example.com/a\0b", 23);
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-nul-url", nul_url), &validated, &error_message));
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-crlf-url", "https://example.com/a\r\nb"), &validated,
      &error_message));
}

TURBO_TEST(
    WinHttpTransport_WriteAllRequestBody_StopsOnOverflowingBytesWritten) {
  const std::vector<uint8_t> body(32, 0xEE);
  RequestContext ctx;
  DWORD win32_err = ERROR_SUCCESS;

  bool ok = WinHttpTransport::WriteAllRequestBody(
      body, ctx,
      [](const uint8_t* /*data*/, DWORD len, DWORD* bytes_written) -> bool {
        *bytes_written = len + 1;
        return true;
      },
      &win32_err);

  ASSERT_FALSE(ok);
  ASSERT_EQ(static_cast<DWORD>(ERROR_WINHTTP_CONNECTION_ERROR), win32_err);
}

TURBO_TEST(TurboHttpExecutor_Shutdown_CancelsAllDuplicateRequestIdCalls) {
  std::mutex sync_mtx;
  std::condition_variable cv;
  int started_count = 0;
  std::atomic<int> cancelled_count{0};

  TurboHttpExecutor executor(
      [&](const ValidatedWinHttpRequest& /*req*/,
          RequestContext& ctx) -> TurboHttpResponse {
        {
          std::lock_guard<std::mutex> lock(sync_mtx);
          ++started_count;
        }
        cv.notify_all();

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!ctx.is_cancelled.load() &&
               std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        if (ctx.is_cancelled.load()) {
          cancelled_count.fetch_add(1);
          return MakeCancelResponse();
        }
        TurboHttpResponse res;
        res.set_status_code(200);
        return res;
      });

  std::mutex done_mtx;
  std::condition_variable done_cv;
  int done_count = 0;

  for (int i = 0; i < 2; ++i) {
    executor.Execute(CreateRequest("dup-shutdown"), [&](TurboHttpResponse /*r*/) {
      {
        std::lock_guard<std::mutex> lock(done_mtx);
        ++done_count;
      }
      done_cv.notify_all();
    });
  }

  {
    std::unique_lock<std::mutex> lock(sync_mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return started_count == 2; }));
  }

  executor.Shutdown();

  {
    std::unique_lock<std::mutex> lock(done_mtx);
    ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(5),
                                 [&] { return done_count == 2; }));
  }
  ASSERT_EQ(2, cancelled_count.load());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

// === Common Pre-Validation Test Vectors (native-layer.md §3.1) ===

TURBO_TEST(
    WinHttpHelpers_ValidateWinHttpRequest_EnforcesCommonPreValidationVectors) {
  ValidatedWinHttpRequest validated;
  std::string err;

  // 1. Empty requestId must be rejected.
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("", "https://example.com/", "GET"), &validated, &err));

  // 2. HTTP methods: no trimming, strict RFC 9110 tchar, uppercase normalized.
  const std::vector<std::string> bad_methods = {
      "", " GET", "GET ", "G T", "GET\r\n", "G:T", "G(T)", "G\xC3\x89"};
  for (const auto& m : bad_methods) {
    ASSERT_FALSE(ValidateWinHttpRequest(
        CreateRequest("req-m", "https://example.com/", m), &validated, &err));
  }
  ASSERT_TRUE(ValidateWinHttpRequest(
      CreateRequest("req-m-lower", "https://example.com/", "get"), &validated,
      &err));
  ASSERT_EQ(std::string("GET"), validated.method);
  ASSERT_TRUE(ValidateWinHttpRequest(
      CreateRequest("req-m-custom", "https://example.com/", "custom-method_1"),
      &validated, &err));
  ASSERT_EQ(std::string("CUSTOM-METHOD_1"), validated.method);

  // 3. URL schemes: only http/https allowed (no ws/wss implicit conversion).
  const std::vector<std::string> bad_schemes = {
      "", "ftp://example.com", "file:///etc/passwd", "ws://example.com",
      "wss://example.com"};
  for (const auto& u : bad_schemes) {
    ASSERT_FALSE(
        ValidateWinHttpRequest(CreateRequest("req-s", u), &validated, &err));
  }

  // 4. URL structure, host, port, invalid/alternative IPv4, invalid IPv6.
  const std::vector<std::string> bad_urls = {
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
      "https://a..b/",
      "https://ex ample.com/",
      "https://example.com/a b",
      "https://example.com/\r\n",
  };
  for (const auto& u : bad_urls) {
    ASSERT_FALSE(
        ValidateWinHttpRequest(CreateRequest("req-u", u), &validated, &err));
  }

  // Valid IPv6 literal (with and without zone ID) keeps brackets in host, and
  // query-only tail prepends "/".
  ASSERT_TRUE(ValidateWinHttpRequest(
      CreateRequest("req-ipv6", "https://[::1]:8443/v1?x=1"), &validated,
      &err));
  ASSERT_TRUE(validated.parsed_url.host == L"[::1]");
  ASSERT_EQ(static_cast<INTERNET_PORT>(8443), validated.parsed_url.port);
  ASSERT_TRUE(validated.parsed_url.path_and_query == L"/v1?x=1");

  ASSERT_TRUE(ValidateWinHttpRequest(
      CreateRequest("req-ipv6-zone", "https://[fe80::1%25eth0]/"), &validated,
      &err));
  ASSERT_TRUE(validated.parsed_url.host == L"[fe80::1%25eth0]");

  ASSERT_TRUE(ValidateWinHttpRequest(
      CreateRequest("req-query-root", "https://example.com?a=1"), &validated,
      &err));
  ASSERT_TRUE(validated.parsed_url.path_and_query == L"/?a=1");

  // Null header keys/values are skipped cleanly.
  {
    flutter::EncodableMap mixed_null_headers = {
        {flutter::EncodableValue(), flutter::EncodableValue("ignored")},
        {flutter::EncodableValue("X-Ignored"), flutter::EncodableValue()},
        {flutter::EncodableValue("X-Kept"), flutter::EncodableValue("ok")},
    };
    ASSERT_TRUE(ValidateWinHttpRequest(
        CreateRequest("req-null-hdr", "https://example.com/", "GET",
                      mixed_null_headers),
        &validated, &err));
    ASSERT_TRUE(validated.formatted_headers == L"X-Kept: ok\r\n");
  }

  // 5. URL userinfo must be rejected without leaking raw URL/credentials.
  const std::vector<std::string> userinfo_urls = {
      "https://alice:secretpass@example.com/path",
      "https://alice@example.com/path",
  };
  for (const auto& u : userinfo_urls) {
    err.clear();
    ASSERT_FALSE(
        ValidateWinHttpRequest(CreateRequest("req-ui", u), &validated, &err));
    ASSERT_TRUE(err.find("alice") == std::string::npos);
    ASSERT_TRUE(err.find("secretpass") == std::string::npos);
    ASSERT_TRUE(err.find("@") == std::string::npos);
  }

  // 6. URL #fragment must be stripped from path_and_query.
  ASSERT_TRUE(ValidateWinHttpRequest(
      CreateRequest("req-frag", "https://example.com/a?b=1#sec"), &validated,
      &err));
  ASSERT_TRUE(validated.parsed_url.path_and_query == L"/a?b=1");

  ASSERT_TRUE(ValidateWinHttpRequest(
      CreateRequest("req-frag-root", "https://example.com#sec"), &validated,
      &err));
  ASSERT_TRUE(validated.parsed_url.path_and_query == L"/");

  // 7. Request header names: strict RFC 9110 tchar only.
  const std::vector<std::string> bad_hdr_names = {
      "", "X Foo", "X:Foo", ":path", "X(Foo)", "X\r\n",
      "X-\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"};
  for (const auto& name : bad_hdr_names) {
    flutter::EncodableMap hdrs = {
        {flutter::EncodableValue(name), flutter::EncodableValue("v")}};
    ASSERT_FALSE(ValidateWinHttpRequest(
        CreateRequest("req-hn", "https://example.com/", "GET", hdrs),
        &validated, &err));
  }

  // 8. Request header values: printable ASCII (0x20..0x7E) + HTAB (0x09) only.
  const std::vector<std::string> bad_hdr_vals = {
      "a\r\nb", "a\nb", std::string("a\0b", 3), "a\x01" "b", "a\x7f" "b",
      "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"};
  for (const auto& val : bad_hdr_vals) {
    flutter::EncodableMap hdrs = {
        {flutter::EncodableValue("X-Test"), flutter::EncodableValue(val)}};
    ASSERT_FALSE(ValidateWinHttpRequest(
        CreateRequest("req-hv", "https://example.com/", "GET", hdrs),
        &validated, &err));
  }

  // 9. GET / HEAD non-empty body must be rejected; null or empty body allowed.
  const std::vector<uint8_t> non_empty_body = {1};
  const std::vector<uint8_t> empty_body;
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-get-body", "https://example.com/", "GET", {},
                    &non_empty_body),
      &validated, &err));
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-head-body", "https://example.com/", "HEAD", {},
                    &non_empty_body),
      &validated, &err));
  ASSERT_FALSE(ValidateWinHttpRequest(
      CreateRequest("req-get-lower-body", "https://example.com/", "get", {},
                    &non_empty_body),
      &validated, &err));
  ASSERT_TRUE(ValidateWinHttpRequest(
      CreateRequest("req-get-empty", "https://example.com/", "GET", {},
                    &empty_body),
      &validated, &err));
  ASSERT_TRUE(ValidateWinHttpRequest(
      CreateRequest("req-head-empty", "https://example.com/", "HEAD", {},
                    &empty_body),
      &validated, &err));
}

TURBO_TEST(
    TurboHttpExecutor_Execute_AfterShutdown_PrioritizesCancelOverPreValidation) {
  TurboHttpExecutor executor;
  executor.Shutdown();

  // Invalid request (empty requestId, invalid URL, bad method) after shutdown
  // must still return "cancel", not "connectionError".
  TurboHttpResponse response =
      ExecuteSync(executor, CreateRequest("", "ftp://invalid", " BAD "));
  ASSERT_NE(nullptr, response.error_code());
  ASSERT_EQ(std::string("cancel"), *response.error_code());
}

TURBO_TEST(TurboHttpExecutor_Execute_AfterShutdown_InvokesCallbackOutsideLock) {
  struct ReentryState {
    std::shared_ptr<TurboHttpExecutor> executor;
    std::mutex mtx;
    std::condition_variable cv;
    bool completed = false;
    bool caught_exception = false;
    std::string outer_error_code;
    std::string inner_error_code;
    size_t observed_active_count = 999;
    bool observed_has_active = true;
  };
  auto state = std::make_shared<ReentryState>();
  state->executor = std::make_shared<TurboHttpExecutor>();
  state->executor->Shutdown();

  std::thread worker([state]() {
    try {
      state->executor->Execute(
          CreateRequest("req-after-shutdown-reenter"),
          [state](TurboHttpResponse outer_res) {
            if (outer_res.error_code() != nullptr) {
              state->outer_error_code = *outer_res.error_code();
            }
            // Reentrant calls from inside the post-shutdown completion callback
            // must not deadlock or throw resource_deadlock_would_occur.
            state->executor->Shutdown();
            state->executor->Cancel("req-after-shutdown-reenter");
            state->observed_active_count =
                state->executor->active_request_count();
            state->observed_has_active =
                state->executor->has_active_request("req-after-shutdown-reenter");
            state->executor->Execute(
                CreateRequest("req-after-shutdown-nested"),
                [state](TurboHttpResponse inner_res) {
                  if (inner_res.error_code() != nullptr) {
                    state->inner_error_code = *inner_res.error_code();
                  }
                });
          });
    } catch (...) {
      state->caught_exception = true;
    }
    {
      std::lock_guard<std::mutex> lock(state->mtx);
      state->completed = true;
    }
    state->cv.notify_all();
  });

  bool completed = false;
  {
    std::unique_lock<std::mutex> lock(state->mtx);
    completed = state->cv.wait_for(lock, std::chrono::seconds(2),
                                   [&] { return state->completed; });
  }
  if (!completed) {
    worker.detach();
    ASSERT_TRUE(completed);
  }
  worker.join();

  ASSERT_FALSE(state->caught_exception);
  ASSERT_EQ(std::string("cancel"), state->outer_error_code);
  ASSERT_EQ(std::string("cancel"), state->inner_error_code);
  ASSERT_EQ(static_cast<size_t>(0), state->observed_active_count);
  ASSERT_FALSE(state->observed_has_active);
}

// === maxResponseBytes, Content-Length & Preallocation ===

TURBO_TEST(
    WinHttpHelpers_ParseRawHttpHeaders_SkipsStage1OnDuplicateConflictOrCommaContentLength) {
  // Conflicting duplicate Content-Length -> must clear content_length.
  {
    const std::wstring raw =
        L"HTTP/1.1 200 OK\r\n"
        L"Content-Length: 10\r\n"
        L"Content-Length: 20\r\n\r\n";
    std::optional<int64_t> content_length;
    ParseRawHttpHeaders(raw, &content_length);
    ASSERT_FALSE(content_length.has_value());
  }

  // Valid followed by invalid Content-Length -> must clear content_length.
  {
    const std::wstring raw =
        L"HTTP/1.1 200 OK\r\n"
        L"Content-Length: 10\r\n"
        L"Content-Length: abc\r\n\r\n";
    std::optional<int64_t> content_length;
    ParseRawHttpHeaders(raw, &content_length);
    ASSERT_FALSE(content_length.has_value());
  }

  // Comma-separated Content-Length -> must clear content_length.
  {
    const std::wstring raw =
        L"HTTP/1.1 200 OK\r\n"
        L"Content-Length: 10, 10\r\n\r\n";
    std::optional<int64_t> content_length;
    ParseRawHttpHeaders(raw, &content_length);
    ASSERT_FALSE(content_length.has_value());
  }

  // Identical duplicate Content-Length -> preserves declared length.
  {
    const std::wstring raw =
        L"HTTP/1.1 200 OK\r\n"
        L"Content-Length: 42\r\n"
        L"Content-Length: 42\r\n\r\n";
    std::optional<int64_t> content_length;
    ParseRawHttpHeaders(raw, &content_length);
    ASSERT_TRUE(content_length.has_value());
    ASSERT_EQ(42, *content_length);
  }
}

TURBO_TEST(
    WinHttpTransport_ReadResponseBodyDirect_CapsPreallocationAndIncludesObservedBytesInError) {
  RequestContext ctx;

  // 1. Huge declared Content-Length with no maxResponseBytes and tiny body must
  //    NOT preallocate megabytes up front (OOM defense).
  {
    const std::vector<uint8_t> tiny_body = {'o', 'k'};
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/static_cast<int64_t>(64) * 1024 * 1024,
        /*max_response_bytes=*/std::nullopt, ctx, MakeSliceReader(tiny_body));
    ASSERT_TRUE(result.ok);
    ASSERT_EQ(tiny_body, result.body);
    ASSERT_TRUE(result.body.capacity() <= 64 * 1024);
  }

  // 2. Stage-2 maxResponseBytesExceeded error message must include BOTH limit
  //    and observed read byte count.
  {
    const std::vector<uint8_t> source(65, 0x22);
    ReadBodyResult result = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/std::nullopt, /*max_response_bytes=*/64, ctx,
        MakeSliceReader(source));
    ASSERT_FALSE(result.ok);
    ASSERT_EQ(std::string("maxResponseBytesExceeded"), result.error_code);
    ASSERT_TRUE(result.error_message.find("64") != std::string::npos);
    ASSERT_TRUE(result.error_message.find("65") != std::string::npos);
  }

  // 3. Negative maxResponseBytes normalizes to 0 (empty OK, 1 byte fails).
  {
    ReadBodyResult empty_res = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/0, /*max_response_bytes=*/-10, ctx,
        [](uint8_t* /*dst*/, DWORD /*max_len*/, DWORD* bytes_read) -> bool {
          *bytes_read = 0;
          return true;
        });
    ASSERT_TRUE(empty_res.ok);
    ASSERT_TRUE(empty_res.body.empty());

    const std::vector<uint8_t> one_byte = {0x7A};
    ReadBodyResult one_res = WinHttpTransport::ReadResponseBodyDirect(
        /*content_length=*/std::nullopt, /*max_response_bytes=*/-10, ctx,
        MakeSliceReader(one_byte));
    ASSERT_FALSE(one_res.ok);
    ASSERT_EQ(std::string("maxResponseBytesExceeded"), one_res.error_code);
  }
}

// === Response Header & StatusMessage Sanitization ===

TURBO_TEST(WinHttpHelpers_SanitizesEmbeddedNulInHeadersAndWideToUtf8) {
  std::wstring raw_with_nul = L"HTTP/1.1 200 OK\r\nX-Nul";
  raw_with_nul.push_back(L'\0');
  raw_with_nul += L"Key: val";
  raw_with_nul.push_back(L'\0');
  raw_with_nul += L"ue\r\n\r\n";

  std::optional<int64_t> content_length;
  flutter::EncodableMap parsed =
      ParseRawHttpHeaders(raw_with_nul, &content_length);
  ASSERT_FALSE(parsed.empty());
  for (const auto& kv : parsed) {
    const auto& key = std::get<std::string>(kv.first);
    ASSERT_TRUE(key.find('\0') == std::string::npos);
    const auto& values = std::get<flutter::EncodableList>(kv.second);
    for (const auto& v : values) {
      const auto& val_str = std::get<std::string>(v);
      ASSERT_TRUE(val_str.find('\0') == std::string::npos);
    }
  }

  // Direct WideToUtf8 sanitization (statusMessage path): embedded NUL removed
  // and unpaired UTF-16 surrogate replaced with U+FFFD valid UTF-8.
  std::wstring status_with_nul = L"OK";
  status_with_nul.push_back(L'\0');
  status_with_nul += L"Reason";
  const std::string sanitized_status = WideToUtf8(status_with_nul);
  ASSERT_EQ(std::string("OKReason"), sanitized_status);
  ASSERT_TRUE(sanitized_status.find('\0') == std::string::npos);

  std::wstring status_with_surrogate = L"Bad";
  status_with_surrogate.push_back(static_cast<wchar_t>(0xD800));
  status_with_surrogate.push_back(L'\0');
  status_with_surrogate += L"End";
  const std::string sanitized_surrogate = WideToUtf8(status_with_surrogate);
  ASSERT_TRUE(sanitized_surrogate.find('\0') == std::string::npos);
  ASSERT_TRUE(sanitized_surrogate.find("\xEF\xBF\xBD") != std::string::npos);
}

// === Lifecycle, Queued Tasks, Concurrent/Reentrant Shutdown & Cancel ===

TURBO_TEST(
    TurboHttpExecutor_Shutdown_InvokesCancelCallbackForAllQueuedUnstartedTasks) {
  // Exceed threadpool maximum (64) so tasks remain queued when Shutdown runs.
  // Win32 threadpools ramp up worker threads gradually, so waiting for the
  // first worker to enter is sufficient to guarantee queued unstarted tasks.
  constexpr int kTotalRequests = 128;

  std::mutex sync_mtx;
  std::condition_variable started_cv;
  int started_count = 0;

  TurboHttpExecutor executor(
      [&](const ValidatedWinHttpRequest& /*req*/,
          RequestContext& ctx) -> TurboHttpResponse {
        {
          std::lock_guard<std::mutex> lock(sync_mtx);
          ++started_count;
        }
        started_cv.notify_all();

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!ctx.is_cancelled.load() &&
               std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return MakeCancelResponse();
      });

  std::mutex done_mtx;
  std::condition_variable done_cv;
  int done_count = 0;
  int cancel_count = 0;

  for (int i = 0; i < kTotalRequests; ++i) {
    executor.Execute(
        CreateRequest("queued-" + std::to_string(i)),
        [&](TurboHttpResponse res) {
          {
            std::lock_guard<std::mutex> lock(done_mtx);
            ++done_count;
            if (res.error_code() != nullptr && *res.error_code() == "cancel") {
              ++cancel_count;
            }
          }
          done_cv.notify_all();
        });
  }

  {
    std::unique_lock<std::mutex> lock(sync_mtx);
    ASSERT_TRUE(started_cv.wait_for(
        lock, std::chrono::seconds(5), [&] { return started_count >= 1; }));
  }

  executor.Shutdown();

  {
    std::unique_lock<std::mutex> lock(done_mtx);
    const bool all_done = done_cv.wait_for(
        lock, std::chrono::seconds(2),
        [&] { return done_count == kTotalRequests; });
    ASSERT_TRUE(all_done);
  }
  ASSERT_EQ(kTotalRequests, cancel_count);
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

TURBO_TEST(
    TurboHttpExecutor_Shutdown_ConcurrentCallersAllWaitForInFlightCompletion) {
  std::mutex sync_mtx;
  std::condition_variable cv;
  bool started = false;
  bool release_worker = false;
  bool cancelled_observed = false;
  std::atomic<bool> worker_finished{false};

  TurboHttpExecutor executor(
      [&](const ValidatedWinHttpRequest& /*req*/,
          RequestContext& ctx) -> TurboHttpResponse {
        {
          std::lock_guard<std::mutex> lock(sync_mtx);
          started = true;
        }
        cv.notify_all();

        {
          std::unique_lock<std::mutex> lock(sync_mtx);
          cv.wait_for(lock, std::chrono::seconds(5),
                      [&] { return release_worker; });
        }
        cancelled_observed = ctx.is_cancelled.load();
        worker_finished.store(true);
        return MakeCancelResponse();
      });

  executor.Execute(CreateRequest("concurrent-shutdown-req"),
                   [](TurboHttpResponse /*res*/) {});

  {
    std::unique_lock<std::mutex> lock(sync_mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return started; }));
  }

  std::atomic<bool> first_returned{false};
  std::atomic<bool> second_returned{false};
  std::mutex t2_mtx;
  std::condition_variable t2_cv;
  bool t2_entering = false;

  std::thread t1([&]() {
    executor.Shutdown();
    first_returned.store(true);
  });

  // Wait until t1 clears active_requests on Shutdown() entry.
  const auto enter_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (executor.active_request_count() > 0 &&
         std::chrono::steady_clock::now() < enter_deadline) {
    std::this_thread::yield();
  }
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());

  std::thread t2([&]() {
    {
      std::lock_guard<std::mutex> lock(t2_mtx);
      t2_entering = true;
    }
    t2_cv.notify_all();
    executor.Shutdown();
    second_returned.store(true);
  });

  {
    std::unique_lock<std::mutex> lock(t2_mtx);
    ASSERT_TRUE(t2_cv.wait_for(lock, std::chrono::seconds(5),
                               [&] { return t2_entering; }));
  }
  // Wait deterministically until both t1 and t2 are parked inside Shutdown().
  const auto park_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (executor.shutdown_waiter_count() < 2 &&
         std::chrono::steady_clock::now() < park_deadline) {
    std::this_thread::yield();
  }
  ASSERT_EQ(static_cast<size_t>(2), executor.shutdown_waiter_count());
  const bool second_returned_early = second_returned.load();

  {
    std::lock_guard<std::mutex> lock(sync_mtx);
    release_worker = true;
  }
  cv.notify_all();

  t1.join();
  t2.join();

  ASSERT_FALSE(second_returned_early);
  ASSERT_TRUE(cancelled_observed);
  ASSERT_TRUE(worker_finished.load());
  ASSERT_TRUE(first_returned.load());
  ASSERT_TRUE(second_returned.load());
}

TURBO_TEST(
    TurboHttpExecutor_Shutdown_ReentrantFromCompletionCallback_DoesNotDeadlock) {
  auto executor = std::make_shared<TurboHttpExecutor>(
      [](const ValidatedWinHttpRequest& /*req*/,
         RequestContext& /*ctx*/) -> TurboHttpResponse {
        TurboHttpResponse res;
        res.set_status_code(200);
        return res;
      });

  auto state = std::make_shared<std::pair<std::mutex, std::condition_variable>>();
  auto done = std::make_shared<bool>(false);

  // Capture shared_ptr to executor so even if the old implementation deadlocks,
  // unwinding on assertion failure does not block in ~TurboHttpExecutor.
  executor->Execute(
      CreateRequest("reentrant-cb-shutdown"),
      [executor, state, done](TurboHttpResponse /*res*/) {
        executor->Shutdown();
        {
          std::lock_guard<std::mutex> lock(state->first);
          *done = true;
        }
        state->second.notify_all();
      });

  {
    std::unique_lock<std::mutex> lock(state->first);
    const bool completed = state->second.wait_for(
        lock, std::chrono::seconds(2), [&] { return *done; });
    ASSERT_TRUE(completed);
  }
  executor->Shutdown();
}

TURBO_TEST(TurboHttpExecutor_Cancel_CancelsAllDuplicateRequestIdEntries) {
  std::mutex sync_mtx;
  std::condition_variable cv;
  int started_count = 0;
  std::atomic<int> cancelled_count{0};

  TurboHttpExecutor executor(
      [&](const ValidatedWinHttpRequest& /*req*/,
          RequestContext& ctx) -> TurboHttpResponse {
        {
          std::lock_guard<std::mutex> lock(sync_mtx);
          ++started_count;
        }
        cv.notify_all();

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!ctx.is_cancelled.load() &&
               std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        if (ctx.is_cancelled.load()) {
          cancelled_count.fetch_add(1);
          return MakeCancelResponse();
        }
        TurboHttpResponse res;
        res.set_status_code(200);
        return res;
      });

  std::mutex done_mtx;
  std::condition_variable done_cv;
  int done_count = 0;

  for (int i = 0; i < 2; ++i) {
    executor.Execute(CreateRequest("dup-cancel"), [&](TurboHttpResponse /*r*/) {
      {
        std::lock_guard<std::mutex> lock(done_mtx);
        ++done_count;
      }
      done_cv.notify_all();
    });
  }

  {
    std::unique_lock<std::mutex> lock(sync_mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return started_count == 2; }));
  }

  executor.Cancel("dup-cancel");

  {
    std::unique_lock<std::mutex> lock(done_mtx);
    ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(5),
                                 [&] { return done_count == 2; }));
  }
  ASSERT_EQ(2, cancelled_count.load());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

TURBO_TEST(TurboHttpExecutor_Cancel_EmptyRequestIdIsNoOp) {
  std::mutex sync_mtx;
  std::condition_variable cv;
  bool started = false;
  bool release = false;
  std::atomic<bool> observed_cancelled{false};

  std::mutex done_mtx;
  std::condition_variable done_cv;
  std::optional<TurboHttpResponse> final_res;

  TurboHttpExecutor executor(
      [&](const ValidatedWinHttpRequest& /*req*/,
          RequestContext& ctx) -> TurboHttpResponse {
        {
          std::lock_guard<std::mutex> lock(sync_mtx);
          started = true;
        }
        cv.notify_all();
        {
          std::unique_lock<std::mutex> lock(sync_mtx);
          cv.wait_for(lock, std::chrono::seconds(5), [&] { return release; });
        }
        observed_cancelled.store(ctx.is_cancelled.load());
        TurboHttpResponse res;
        res.set_status_code(200);
        return res;
      });

  executor.Execute(CreateRequest("active-req"), [&](TurboHttpResponse res) {
    {
      std::lock_guard<std::mutex> lock(done_mtx);
      final_res = std::move(res);
    }
    done_cv.notify_all();
  });

  {
    std::unique_lock<std::mutex> lock(sync_mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return started; }));
  }

  // Empty requestId must be a safe no-op and must not affect other requests.
  executor.Cancel("");
  ASSERT_TRUE(executor.has_active_request("active-req"));

  {
    std::lock_guard<std::mutex> lock(sync_mtx);
    release = true;
  }
  cv.notify_all();

  {
    std::unique_lock<std::mutex> lock(done_mtx);
    ASSERT_TRUE(done_cv.wait_for(lock, std::chrono::seconds(5),
                                 [&] { return final_res.has_value(); }));
  }
  ASSERT_FALSE(observed_cancelled.load());
  ASSERT_EQ(nullptr, final_res->error_code());
  ASSERT_EQ(200, *final_res->status_code());
}

TURBO_TEST(RequestContext_WithRequestHandle_RejectsUseAfterCancelOrClose) {
  RequestContext ctx;
  HINTERNET test_handle = WinHttpOpen(
      L"flutter_turbo_fetch_test/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  ASSERT_NE(nullptr, test_handle);
  ASSERT_TRUE(ctx.SetRequestHandle(test_handle));

  int borrow_calls = 0;
  ASSERT_TRUE(ctx.WithRequestHandle([&](HINTERNET h) {
    ASSERT_EQ(test_handle, h);
    ++borrow_calls;
  }));
  ASSERT_EQ(1, borrow_calls);

  ctx.Cancel();
  ASSERT_FALSE(ctx.WithRequestHandle([&](HINTERNET /*h*/) { ++borrow_calls; }));
  ASSERT_EQ(1, borrow_calls);

  // Also verify CloseRequestHandle without cancel prevents further borrows.
  RequestContext ctx2;
  HINTERNET test_handle2 = WinHttpOpen(
      L"flutter_turbo_fetch_test/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  ASSERT_NE(nullptr, test_handle2);
  ASSERT_TRUE(ctx2.SetRequestHandle(test_handle2));
  ctx2.CloseRequestHandle();
  ASSERT_FALSE(
      ctx2.WithRequestHandle([&](HINTERNET /*h*/) { ++borrow_calls; }));
  ASSERT_EQ(1, borrow_calls);
}

TURBO_TEST(
    RequestContext_WithRequestHandle_DefersCloseUntilActiveApiCallReturns) {
  HINTERNET session = WinHttpOpen(
      L"flutter_turbo_fetch_test/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
  ASSERT_NE(nullptr, session);
  ScopedWinHttpHandle session_guard(session);

  HINTERNET conn = WinHttpConnect(session, L"127.0.0.1", 80, 0);
  ASSERT_NE(nullptr, conn);
  ScopedWinHttpHandle conn_guard(conn);

  struct CloseObserver {
    std::mutex mtx;
    std::condition_variable cv;
    bool closing_fired = false;
  };
  struct CloseHandler {
    static void CALLBACK OnStatus(HINTERNET /*h*/,
                                  DWORD_PTR context,
                                  DWORD status,
                                  LPVOID /*info*/,
                                  DWORD /*info_len*/) {
      if (context == 0 || status != WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        return;
      }
      auto* holder = reinterpret_cast<std::shared_ptr<CloseObserver>*>(context);
      auto obs = *holder;
      {
        std::lock_guard<std::mutex> lock(obs->mtx);
        obs->closing_fired = true;
      }
      obs->cv.notify_all();
      delete holder;
    }
  };

  auto verify_deferred_close = [&](bool use_cancel) {
    HINTERNET req = WinHttpOpenRequest(conn, L"GET", L"/", nullptr,
                                       WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    ASSERT_NE(nullptr, req);

    auto observer = std::make_shared<CloseObserver>();
    auto pinned = std::make_unique<std::shared_ptr<CloseObserver>>(observer);
    DWORD_PTR ctx_val = reinterpret_cast<DWORD_PTR>(pinned.get());
    ASSERT_TRUE(WinHttpSetOption(req, WINHTTP_OPTION_CONTEXT_VALUE, &ctx_val,
                                 sizeof(ctx_val)) != FALSE);
    ASSERT_NE(WINHTTP_INVALID_STATUS_CALLBACK,
              WinHttpSetStatusCallback(req, &CloseHandler::OnStatus,
                                       WINHTTP_CALLBACK_FLAG_HANDLES, 0));
    pinned.release();

    RequestContext ctx;
    ASSERT_TRUE(ctx.SetRequestHandle(req));

    std::mutex sync_mtx;
    std::condition_variable sync_cv;
    bool entered = false;
    bool close_returned = false;
    bool handle_valid_during_call = false;
    bool closing_during_call = true;

    std::thread api_thread([&]() {
      ctx.WithRequestHandle([&](HINTERNET h) {
        {
          std::lock_guard<std::mutex> lock(sync_mtx);
          entered = true;
        }
        sync_cv.notify_all();

        {
          std::unique_lock<std::mutex> lock(sync_mtx);
          sync_cv.wait_for(lock, std::chrono::seconds(5),
                           [&] { return close_returned; });
        }

        // While inside WithRequestHandle, Cancel() / CloseRequestHandle() must
        // defer WinHttpCloseHandle so the handle remains valid (no ABA/UAC).
        DWORD timeout_ms = 0;
        DWORD size = sizeof(timeout_ms);
        handle_valid_during_call =
            WinHttpQueryOption(h, WINHTTP_OPTION_CONNECT_TIMEOUT, &timeout_ms,
                               &size) != FALSE;
        {
          std::lock_guard<std::mutex> lock(observer->mtx);
          closing_during_call = observer->closing_fired;
        }
      });
    });

    {
      std::unique_lock<std::mutex> lock(sync_mtx);
      ASSERT_TRUE(sync_cv.wait_for(lock, std::chrono::seconds(5),
                                   [&] { return entered; }));
    }

    if (use_cancel) {
      ctx.Cancel();
    } else {
      ctx.CloseRequestHandle();
    }
    {
      std::lock_guard<std::mutex> lock(sync_mtx);
      close_returned = true;
    }
    sync_cv.notify_all();

    api_thread.join();

    // Immediately after WithRequestHandle returns, the deferred close must fire.
    bool closing_after_exit = false;
    {
      std::unique_lock<std::mutex> lock(observer->mtx);
      closing_after_exit = observer->cv.wait_for(
          lock, std::chrono::seconds(2),
          [&] { return observer->closing_fired; });
    }

    ASSERT_TRUE(handle_valid_during_call);
    ASSERT_FALSE(closing_during_call);
    ASSERT_TRUE(closing_after_exit);
    ASSERT_FALSE(ctx.WithRequestHandle([](HINTERNET /*h*/) {}));
  };

  // Subcase 1: Concurrent Cancel() defers close until active API call returns.
  verify_deferred_close(/*use_cancel=*/true);
  // Subcase 2: Concurrent CloseRequestHandle() also defers close safely.
  verify_deferred_close(/*use_cancel=*/false);
}

// === Loopback WinHTTP Integration Tests ===

TURBO_TEST(
    WinHttpTransport_Loopback_ExcludesBodylessResponsesFromStage1MaxResponseBytes) {
  LoopbackHttpServer server([](const RecordedHttpRequest& req) -> std::string {
    if (req.method == "HEAD") {
      return "HTTP/1.1 200 OK\r\nContent-Length: 10000\r\nConnection: close\r\n\r\n";
    }
    if (req.target == "/204") {
      return "HTTP/1.1 204 No Content\r\nContent-Length: 10000\r\nConnection: close\r\n\r\n";
    }
    if (req.target == "/304") {
      return "HTTP/1.1 304 Not Modified\r\nContent-Length: 10000\r\nConnection: close\r\n\r\n";
    }
    if (req.target == "/redir-big-intermediate") {
      const std::string body(64, 'r');
      return "HTTP/1.1 302 Found\r\n"
             "Location: /small-final\r\n"
             "Content-Length: " +
             std::to_string(body.size()) +
             "\r\nConnection: close\r\n\r\n" + body;
    }
    if (req.target == "/small-final") {
      return "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\nfine";
    }
    if (req.target == "/3xx-no-location") {
      return "HTTP/1.1 300 Multiple Choices\r\n"
             "Content-Length: 10000\r\n"
             "Connection: close\r\n\r\n";
    }
    return "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
  });

  TurboHttpExecutor executor;

  // HEAD with Content-Length > maxResponseBytes must succeed.
  {
    TurboHttpResponse res = ExecuteSync(
        executor,
        CreateRequest("lb-head", server.Url("/head"), "HEAD", {}, nullptr, 16));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(200, *res.status_code());
    ASSERT_NE(nullptr, res.body());
    ASSERT_TRUE(res.body()->empty());
  }

  // 204 No Content with Content-Length > maxResponseBytes must succeed.
  {
    TurboHttpResponse res = ExecuteSync(
        executor,
        CreateRequest("lb-204", server.Url("/204"), "GET", {}, nullptr, 16));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(204, *res.status_code());
    ASSERT_NE(nullptr, res.body());
    ASSERT_TRUE(res.body()->empty());
  }

  // 304 Not Modified with Content-Length > maxResponseBytes must succeed.
  {
    TurboHttpResponse res = ExecuteSync(
        executor,
        CreateRequest("lb-304", server.Url("/304"), "GET", {}, nullptr, 16));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(304, *res.status_code());
    ASSERT_NE(nullptr, res.body());
    ASSERT_TRUE(res.body()->empty());
  }

  // Redirect intermediate response with Content-Length > maxResponseBytes
  // followed by final response within limit must succeed.
  {
    TurboHttpResponse res = ExecuteSync(
        executor,
        CreateRequest("lb-redir-mid", server.Url("/redir-big-intermediate"),
                      "GET", {}, nullptr, 16));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(200, *res.status_code());
    ASSERT_NE(nullptr, res.body());
    const std::string body(res.body()->begin(), res.body()->end());
    ASSERT_EQ(std::string("fine"), body);
  }

  // Final 3xx without Location when followRedirects=true must enforce stage-1.
  {
    TurboHttpResponse res = ExecuteSync(
        executor, CreateRequest("lb-3xx-final", server.Url("/3xx-no-location"),
                                "GET", {}, nullptr, 16));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string("maxResponseBytesExceeded"), *res.error_code());
  }

  executor.Shutdown();
}

TURBO_TEST(
    WinHttpTransport_Loopback_ResendsBodyOn307And308RedirectsAndCapsResendLoop) {
  LoopbackHttpServer server([](const RecordedHttpRequest& req) -> std::string {
    if (req.target == "/redirect-307") {
      return "HTTP/1.1 307 Temporary Redirect\r\n"
             "Location: /final\r\n"
             "Content-Length: 0\r\n"
             "Connection: close\r\n\r\n";
    }
    if (req.target == "/redirect-308") {
      return "HTTP/1.1 308 Permanent Redirect\r\n"
             "Location: /final\r\n"
             "Content-Length: 0\r\n"
             "Connection: close\r\n\r\n";
    }
    if (req.target == "/final") {
      const std::string reply = req.method + ":" + req.body;
      return "HTTP/1.1 200 OK\r\n"
             "Content-Length: " +
             std::to_string(reply.size()) +
             "\r\nConnection: close\r\n\r\n" + reply;
    }
    if (req.target == "/loop-307") {
      return "HTTP/1.1 307 Temporary Redirect\r\n"
             "Location: /loop-307\r\n"
             "Content-Length: 0\r\n"
             "Connection: close\r\n\r\n";
    }
    return "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  });

  TurboHttpExecutor executor;
  const std::vector<uint8_t> payload = {'h', 'e', 'l', 'l', 'o', '-', 'b', 'o',
                                        'd', 'y'};

  // 307 preserves POST + body without duplicating custom request headers.
  {
    flutter::EncodableMap custom_hdrs = {
        {flutter::EncodableValue("X-Once"), flutter::EncodableValue("v1")},
    };
    TurboHttpResponse res = ExecuteSync(
        executor, CreateRequest("lb-307", server.Url("/redirect-307"), "POST",
                                custom_hdrs, &payload));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(200, *res.status_code());
    ASSERT_NE(nullptr, res.body());
    const std::string body_str(res.body()->begin(), res.body()->end());
    ASSERT_EQ(std::string("POST:hello-body"), body_str);

    const auto recorded = server.recorded_requests();
    ASSERT_TRUE(recorded.size() >= 2);
    const auto& final_hop = recorded.back();
    ASSERT_EQ(std::string("/final"), final_hop.target);
    auto hdr_it = final_hop.multi_headers.find("x-once");
    ASSERT_TRUE(hdr_it != final_hop.multi_headers.end());
    ASSERT_EQ(static_cast<size_t>(1), hdr_it->second.size());
    ASSERT_EQ(std::string("v1"), hdr_it->second[0]);
  }

  // 308 preserves PUT + body.
  {
    TurboHttpResponse res = ExecuteSync(
        executor, CreateRequest("lb-308", server.Url("/redirect-308"), "PUT",
                                {}, &payload));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(200, *res.status_code());
    ASSERT_NE(nullptr, res.body());
    const std::string body_str(res.body()->begin(), res.body()->end());
    ASSERT_EQ(std::string("PUT:hello-body"), body_str);
  }

  // Infinite 307 loop must fail with connectionError.
  {
    TurboHttpResponse res = ExecuteSync(
        executor, CreateRequest("lb-307-loop", server.Url("/loop-307"), "POST",
                                {}, &payload));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string("connectionError"), *res.error_code());
  }

  executor.Shutdown();
}

TURBO_TEST(
    WinHttpTransport_Loopback_DisablesAutomaticCookiesAndBlocksNonHttpRedirect) {
  LoopbackHttpServer server([](const RecordedHttpRequest& req) -> std::string {
    if (req.target == "/set-cookie") {
      return "HTTP/1.1 200 OK\r\n"
             "Set-Cookie: sid=secret123; Path=/\r\n"
             "Content-Length: 2\r\n"
             "Connection: close\r\n\r\nok";
    }
    if (req.target == "/check-cookie") {
      auto it = req.headers.find("cookie");
      const std::string reply = (it != req.headers.end()) ? it->second : "none";
      return "HTTP/1.1 200 OK\r\n"
             "Content-Length: " +
             std::to_string(reply.size()) +
             "\r\nConnection: close\r\n\r\n" + reply;
    }
    if (req.target == "/bad-scheme") {
      return "HTTP/1.1 302 Found\r\n"
             "Location: ftp://example.com/file\r\n"
             "Content-Length: 0\r\n"
             "Connection: close\r\n\r\n";
    }
    if (req.target == "/no-follow") {
      return "HTTP/1.1 302 Found\r\n"
             "Location: /other\r\n"
             "Content-Length: 4\r\n"
             "Connection: close\r\n\r\nbody";
    }
    return "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  });

  TurboHttpExecutor executor;

  // 1. First response sets a cookie; second request must NOT send Cookie back.
  {
    TurboHttpResponse res1 = ExecuteSync(
        executor, CreateRequest("lb-cookie-1", server.Url("/set-cookie")));
    ASSERT_EQ(nullptr, res1.error_code());
    ASSERT_EQ(200, *res1.status_code());

    TurboHttpResponse res2 = ExecuteSync(
        executor, CreateRequest("lb-cookie-2", server.Url("/check-cookie")));
    ASSERT_EQ(nullptr, res2.error_code());
    ASSERT_EQ(200, *res2.status_code());
    ASSERT_NE(nullptr, res2.body());
    const std::string reply(res2.body()->begin(), res2.body()->end());
    ASSERT_EQ(std::string("none"), reply);
  }

  // 2. Non-http/https redirect must fail closed with connectionError.
  {
    TurboHttpResponse res = ExecuteSync(
        executor, CreateRequest("lb-bad-scheme", server.Url("/bad-scheme")));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string("connectionError"), *res.error_code());
  }

  // 3. followRedirects=false returns 302 with body and Location header.
  {
    const int64_t timeout_ms = 5000;
    TurboHttpRequest no_follow_req(
        "lb-no-follow", server.Url("/no-follow"), "GET",
        flutter::EncodableMap{}, nullptr, &timeout_ms, &timeout_ms,
        &timeout_ms, /*follow_redirects=*/false,
        /*allow_bad_certificates=*/false, nullptr);
    TurboHttpResponse res = ExecuteSync(executor, no_follow_req);
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(302, *res.status_code());
    ASSERT_NE(nullptr, res.headers());
    auto loc_it = res.headers()->find(flutter::EncodableValue("location"));
    ASSERT_TRUE(loc_it != res.headers()->end());
    const auto& loc_list = std::get<flutter::EncodableList>(loc_it->second);
    ASSERT_EQ(static_cast<size_t>(1), loc_list.size());
    ASSERT_EQ(std::string("/other"), std::get<std::string>(loc_list[0]));
    ASSERT_NE(nullptr, res.body());
    const std::string body(res.body()->begin(), res.body()->end());
    ASSERT_EQ(std::string("body"), body);
  }

  // 4. Wire check: #fragment stripped, lowercase method uppercased, empty
  //    header value preserved on wire.
  {
    flutter::EncodableMap hdrs = {
        {flutter::EncodableValue("X-Empty-Val"), flutter::EncodableValue("")},
    };
    TurboHttpResponse res = ExecuteSync(
        executor, CreateRequest("lb-wire",
                                server.Url("/wire?k=1#fragment-must-go"),
                                "get", hdrs));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_EQ(200, *res.status_code());

    const auto recorded = server.recorded_requests();
    ASSERT_FALSE(recorded.empty());
    const auto& last = recorded.back();
    ASSERT_EQ(std::string("GET"), last.method);
    ASSERT_EQ(std::string("/wire?k=1"), last.target);
    ASSERT_TRUE(last.headers.find("x-empty-val") != last.headers.end());
    ASSERT_EQ(std::string(""), last.headers.at("x-empty-val"));
  }

  executor.Shutdown();
}

TURBO_TEST(
    WinHttpTransport_Loopback_CancelInterruptsInFlightReceiveCleanly) {
  std::mutex srv_mtx;
  std::condition_variable srv_cv;
  bool request_received = false;
  bool release_server = false;

  LoopbackHttpServer server([&](const RecordedHttpRequest& /*req*/) -> std::string {
    {
      std::lock_guard<std::mutex> lock(srv_mtx);
      request_received = true;
    }
    srv_cv.notify_all();

    std::unique_lock<std::mutex> lock(srv_mtx);
    srv_cv.wait_for(lock, std::chrono::seconds(5),
                    [&] { return release_server; });
    return "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
  });

  TurboHttpExecutor executor;
  std::mutex res_mtx;
  std::condition_variable res_cv;
  std::optional<TurboHttpResponse> final_res;

  executor.Execute(
      CreateRequest("lb-cancel-inflight", server.Url("/stall")),
      [&](TurboHttpResponse res) {
        {
          std::lock_guard<std::mutex> lock(res_mtx);
          final_res = std::move(res);
        }
        res_cv.notify_all();
      });

  {
    std::unique_lock<std::mutex> lock(srv_mtx);
    ASSERT_TRUE(srv_cv.wait_for(lock, std::chrono::seconds(5),
                                [&] { return request_received; }));
  }

  executor.Cancel("lb-cancel-inflight");

  {
    std::unique_lock<std::mutex> lock(res_mtx);
    ASSERT_TRUE(res_cv.wait_for(lock, std::chrono::seconds(5),
                                [&] { return final_res.has_value(); }));
  }
  ASSERT_NE(nullptr, final_res->error_code());
  ASSERT_EQ(std::string("cancel"), *final_res->error_code());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());

  {
    std::lock_guard<std::mutex> lock(srv_mtx);
    release_server = true;
  }
  srv_cv.notify_all();
  server.Stop();
  executor.Shutdown();
}

TURBO_TEST(
    WinHttpTransport_Loopback_AsyncMultiChunkLargeBodyAndMaxResponseBytesStage2) {
  const std::string large_payload(160 * 1024 + 37, 'A');
  LoopbackHttpServer server(
      [&large_payload](const RecordedHttpRequest& req) -> std::string {
        if (req.target == "/empty") {
          return "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n"
                 "Connection: close\r\n\r\n";
        }
        if (req.target == "/large") {
          return "HTTP/1.1 200 OK\r\n"
                 "Content-Length: " +
                 std::to_string(large_payload.size()) +
                 "\r\nConnection: close\r\n\r\n" + large_payload;
        }
        if (req.target == "/chunked-oversize") {
          // Chunked response without Content-Length exceeding maxResponseBytes.
          const std::string chunk1(32, 'x');
          const std::string chunk2(32, 'y');
          return "HTTP/1.1 200 OK\r\n"
                 "Transfer-Encoding: chunked\r\n"
                 "Connection: close\r\n\r\n"
                 "20\r\n" +
                 chunk1 + "\r\n20\r\n" + chunk2 + "\r\n0\r\n\r\n";
        }
        return "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n"
               "Connection: close\r\n\r\n";
      });

  TurboHttpExecutor executor;

  // 1. Empty 200 OK completes cleanly via HEADERS_AVAILABLE -> READ_COMPLETE(0).
  {
    TurboHttpResponse res =
        ExecuteSync(executor, CreateRequest("lb-empty", server.Url("/empty")));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(200, *res.status_code());
    ASSERT_NE(nullptr, res.body());
    ASSERT_TRUE(res.body()->empty());
  }

  // 2. Multi-chunk (> 64 KiB) direct read completes with exact payload.
  {
    TurboHttpResponse res =
        ExecuteSync(executor, CreateRequest("lb-large", server.Url("/large")));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(200, *res.status_code());
    ASSERT_NE(nullptr, res.body());
    ASSERT_EQ(large_payload.size(), res.body()->size());
    const std::string got(res.body()->begin(), res.body()->end());
    ASSERT_EQ(large_payload, got);
  }

  // 3. Stage-2 maxResponseBytes enforcement on chunked stream without
  //    Content-Length aborts with maxResponseBytesExceeded and includes both
  //    observed bytes (41) and limit (40) in the error message.
  {
    TurboHttpResponse res = ExecuteSync(
        executor, CreateRequest("lb-chunked-limit",
                                server.Url("/chunked-oversize"), "GET", {},
                                nullptr, /*max_response_bytes=*/40));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string("maxResponseBytesExceeded"), *res.error_code());
    ASSERT_NE(nullptr, res.error_message());
    ASSERT_TRUE(res.error_message()->find("40") != std::string::npos);
    ASSERT_TRUE(res.error_message()->find("41") != std::string::npos);
  }

  server.Stop();
  executor.Shutdown();
}

TURBO_TEST(WinHttpTransport_Loopback_AsyncPostLargeBodyMultiWrite) {
  LoopbackHttpServer server([](const RecordedHttpRequest& req) -> std::string {
    const std::string reply = std::to_string(req.body.size());
    return "HTTP/1.1 200 OK\r\n"
           "Content-Length: " +
           std::to_string(reply.size()) +
           "\r\nConnection: close\r\n\r\n" + reply;
  });

  TurboHttpExecutor executor;
  std::vector<uint8_t> payload(128 * 1024 + 19);
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<uint8_t>('a' + (i % 26));
  }

  TurboHttpResponse res = ExecuteSync(
      executor, CreateRequest("lb-post-large", server.Url("/upload"), "POST",
                              {}, &payload));
  ASSERT_EQ(nullptr, res.error_code());
  ASSERT_NE(nullptr, res.status_code());
  ASSERT_EQ(200, *res.status_code());
  ASSERT_NE(nullptr, res.body());
  const std::string reply(res.body()->begin(), res.body()->end());
  ASSERT_EQ(std::to_string(payload.size()), reply);

  const auto recorded = server.recorded_requests();
  ASSERT_EQ(static_cast<size_t>(1), recorded.size());
  ASSERT_EQ(payload.size(), recorded[0].body.size());
  const std::string expected_body(payload.begin(), payload.end());
  ASSERT_EQ(expected_body, recorded[0].body);

  server.Stop();
  executor.Shutdown();
}

TURBO_TEST(
    WinHttpTransport_Loopback_AsyncRequestErrorClassifiesTimeoutAndConnectionError) {
  std::mutex srv_mtx;
  std::condition_variable srv_cv;
  bool release_server = false;

  LoopbackHttpServer server(
      [&](const RecordedHttpRequest& req) -> std::string {
        if (req.target == "/stall-timeout") {
          std::unique_lock<std::mutex> lock(srv_mtx);
          srv_cv.wait_for(lock, std::chrono::seconds(5),
                          [&] { return release_server; });
          return "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
                 "Connection: close\r\n\r\nok";
        }
        // Returning empty string closes the socket without sending a response,
        // triggering a wire-level connection error in WinHTTP.
        return "";
      });

  struct ServerReleaseGuard {
    std::mutex* mtx;
    std::condition_variable* cv;
    bool* flag;
    ~ServerReleaseGuard() {
      {
        std::lock_guard<std::mutex> lock(*mtx);
        *flag = true;
      }
      cv->notify_all();
    }
  } release_guard{&srv_mtx, &srv_cv, &release_server};

  TurboHttpExecutor executor;

  // 1. Premature EOF / missing response maps to connectionError via async
  //    REQUEST_ERROR -> HANDLE_CLOSING.
  {
    TurboHttpResponse res = ExecuteSync(
        executor, CreateRequest("lb-async-eof", server.Url("/drop")));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string("connectionError"), *res.error_code());
  }

  // 2. Stalled server triggers receiveTimeout via async
  //    REQUEST_ERROR(ERROR_WINHTTP_TIMEOUT) -> HANDLE_CLOSING.
  {
    const int64_t connect_ms = 5000;
    const int64_t send_ms = 5000;
    const int64_t receive_ms = 200;
    TurboHttpRequest timeout_req(
        "lb-async-timeout", server.Url("/stall-timeout"), "GET",
        flutter::EncodableMap{}, nullptr, &connect_ms, &receive_ms, &send_ms,
        /*follow_redirects=*/true, /*allow_bad_certificates=*/false, nullptr);
    TurboHttpResponse res = ExecuteSync(executor, timeout_req);
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string("receiveTimeout"), *res.error_code());
  }

  executor.Shutdown();
}

TURBO_TEST(
    WinHttpTransport_Loopback_AsyncShutdownWaitsForHandleClosingAndCancelCallback) {
  std::mutex srv_mtx;
  std::condition_variable srv_cv;
  bool request_received = false;
  bool release_server = false;

  LoopbackHttpServer server(
      [&](const RecordedHttpRequest& /*req*/) -> std::string {
        {
          std::lock_guard<std::mutex> lock(srv_mtx);
          request_received = true;
        }
        srv_cv.notify_all();

        std::unique_lock<std::mutex> lock(srv_mtx);
        srv_cv.wait_for(lock, std::chrono::seconds(5),
                        [&] { return release_server; });
        return "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
               "Connection: close\r\n\r\nok";
      });

  struct ServerReleaseGuard {
    std::mutex* mtx;
    std::condition_variable* cv;
    bool* flag;
    ~ServerReleaseGuard() {
      {
        std::lock_guard<std::mutex> lock(*mtx);
        *flag = true;
      }
      cv->notify_all();
    }
  } release_guard{&srv_mtx, &srv_cv, &release_server};

  // Declare callback state BEFORE executor so ~TurboHttpExecutor() finishes
  // all callbacks before any captured objects are destroyed on unwind.
  std::atomic<int> callback_count{0};
  std::string observed_error_code;
  std::mutex cb_mtx;

  TurboHttpExecutor executor;

  executor.Execute(
      CreateRequest("lb-shutdown-inflight", server.Url("/stall")),
      [&](TurboHttpResponse res) {
        callback_count.fetch_add(1);
        std::lock_guard<std::mutex> lock(cb_mtx);
        if (res.error_code() != nullptr) {
          observed_error_code = *res.error_code();
        }
      });

  {
    std::unique_lock<std::mutex> lock(srv_mtx);
    ASSERT_TRUE(srv_cv.wait_for(lock, std::chrono::seconds(5),
                                [&] { return request_received; }));
  }

  // External Shutdown() must interrupt the pending async handle and wait for
  // HANDLE_CLOSING and completion callback delivery before returning.
  executor.Shutdown();

  ASSERT_EQ(1, callback_count.load());
  {
    std::lock_guard<std::mutex> lock(cb_mtx);
    ASSERT_EQ(std::string("cancel"), observed_error_code);
  }
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
}

TURBO_TEST(
    WinHttpTransport_Loopback_AsyncReentrantShutdownFromCompletionCallback_DoesNotDeadlock) {
  LoopbackHttpServer server([](const RecordedHttpRequest& /*req*/) {
    return "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
  });

  auto executor = std::make_shared<TurboHttpExecutor>();
  auto mtx = std::make_shared<std::mutex>();
  auto cv = std::make_shared<std::condition_variable>();
  auto done = std::make_shared<bool>(false);
  auto status_code = std::make_shared<int64_t>(0);

  executor->Execute(
      CreateRequest("lb-reentrant-shutdown", server.Url("/ok")),
      [executor, mtx, cv, done, status_code](TurboHttpResponse res) {
        if (res.status_code() != nullptr) {
          *status_code = *res.status_code();
        }
        // Reentrant Shutdown() from WinHTTP's HANDLE_CLOSING callback thread
        // must not deadlock.
        executor->Shutdown();
        {
          std::lock_guard<std::mutex> lock(*mtx);
          *done = true;
        }
        cv->notify_all();
      });

  {
    std::unique_lock<std::mutex> lock(*mtx);
    ASSERT_TRUE(cv->wait_for(lock, std::chrono::seconds(5),
                             [&] { return *done; }));
  }
  ASSERT_EQ(200, *status_code);

  // Final teardown on external thread completes cleanly.
  executor->Shutdown();
  server.Stop();
}

TURBO_TEST(
    WinHttpTransport_Loopback_AsyncCancelDoesNotInvokeCompletionSynchronouslyOnCallerThread) {
  std::mutex srv_mtx;
  std::condition_variable srv_cv;
  bool request_received = false;
  bool release_server = false;

  LoopbackHttpServer server(
      [&](const RecordedHttpRequest& /*req*/) -> std::string {
        {
          std::lock_guard<std::mutex> lock(srv_mtx);
          request_received = true;
        }
        srv_cv.notify_all();

        std::unique_lock<std::mutex> lock(srv_mtx);
        srv_cv.wait_for(lock, std::chrono::seconds(5),
                        [&] { return release_server; });
        return "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
               "Connection: close\r\n\r\nok";
      });

  struct ServerReleaseGuard {
    std::mutex* mtx;
    std::condition_variable* cv;
    bool* flag;
    ~ServerReleaseGuard() {
      {
        std::lock_guard<std::mutex> lock(*mtx);
        *flag = true;
      }
      cv->notify_all();
    }
  } release_guard{&srv_mtx, &srv_cv, &release_server};

  // Declare callback state BEFORE executor so ~TurboHttpExecutor() finishes
  // all callbacks before any captured objects are destroyed on unwind.
  std::mutex res_mtx;
  std::condition_variable res_cv;
  std::optional<TurboHttpResponse> final_res;
  std::thread::id callback_tid{};

  TurboHttpExecutor executor;

  executor.Execute(
      CreateRequest("lb-cancel-thread", server.Url("/stall")),
      [&](TurboHttpResponse res) {
        {
          std::lock_guard<std::mutex> lock(res_mtx);
          callback_tid = std::this_thread::get_id();
          final_res = std::move(res);
        }
        res_cv.notify_all();
      });

  {
    std::unique_lock<std::mutex> lock(srv_mtx);
    ASSERT_TRUE(srv_cv.wait_for(lock, std::chrono::seconds(5),
                                [&] { return request_received; }));
  }

  const std::thread::id caller_tid = std::this_thread::get_id();
  executor.Cancel("lb-cancel-thread");

  {
    std::unique_lock<std::mutex> lock(res_mtx);
    ASSERT_TRUE(res_cv.wait_for(lock, std::chrono::seconds(5),
                                [&] { return final_res.has_value(); }));
  }
  ASSERT_NE(nullptr, final_res->error_code());
  ASSERT_EQ(std::string("cancel"), *final_res->error_code());
  ASSERT_NE(caller_tid, callback_tid);

  executor.Shutdown();
}

TURBO_TEST(
    WinHttpTransport_Loopback_IgnoresChunkedTrailerContentLengthAndExcludes1xx) {
  LoopbackHttpServer server([](const RecordedHttpRequest& req) -> std::string {
    if (req.target == "/chunked-trailer") {
      return "HTTP/1.1 200 OK\r\n"
             "Transfer-Encoding: chunked\r\n"
             "Trailer: Content-Length, X-Trailer\r\n"
             "Connection: close\r\n\r\n"
             "4\r\ntest\r\n"
             "0\r\n"
             "Content-Length: 999999\r\n"
             "X-Trailer: leaked\r\n"
             "\r\n";
    }
    if (req.target == "/1xx-early") {
      return "HTTP/1.1 103 Early Hints\r\n"
             "Link: </style.css>; rel=preload\r\n"
             "Content-Length: 999999\r\n"
             "\r\n"
             "HTTP/1.1 200 OK\r\n"
             "Content-Length: 2\r\n"
             "Connection: close\r\n\r\n"
             "ok";
    }
    return "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n"
           "Connection: close\r\n\r\n";
  });

  TurboHttpExecutor executor;

  // 1. Chunked trailer Content-Length > maxResponseBytes must not trigger
  //    stage-1/2 failure and trailer headers must not leak into headers map.
  {
    TurboHttpResponse res = ExecuteSync(
        executor, CreateRequest("lb-trailer", server.Url("/chunked-trailer"),
                                "GET", {}, nullptr, /*max_response_bytes=*/16));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(200, *res.status_code());
    ASSERT_NE(nullptr, res.body());
    const std::string body(res.body()->begin(), res.body()->end());
    ASSERT_EQ(std::string("test"), body);
    ASSERT_NE(nullptr, res.headers());
    ASSERT_TRUE(res.headers()->find(flutter::EncodableValue("x-trailer")) ==
                res.headers()->end());
  }

  // 2. Intermediate 1xx (103 Early Hints) with oversized Content-Length must
  //    not trigger stage-1 maxResponseBytesExceeded before final 200 OK.
  {
    TurboHttpResponse res = ExecuteSync(
        executor, CreateRequest("lb-1xx", server.Url("/1xx-early"), "GET", {},
                                nullptr, /*max_response_bytes=*/16));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(200, *res.status_code());
    ASSERT_NE(nullptr, res.body());
    const std::string body(res.body()->begin(), res.body()->end());
    ASSERT_EQ(std::string("ok"), body);
  }

  executor.Shutdown();
}

}  // namespace test
}  // namespace flutter_turbo_fetch

