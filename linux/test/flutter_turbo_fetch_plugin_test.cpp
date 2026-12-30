#include "flutter_turbo_fetch_plugin.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "test/loopback_http_server.h"
#include "test/test_assertions.h"

namespace flutter_turbo_fetch {
namespace test {

TURBO_TEST(FlutterTurboFetchPlugin_ExecuteAndCancelDelegateToExecutor) {
  TurboSessionManager session_manager;
  std::shared_ptr<CurlRequestContext> captured_ctx;
  std::function<void(TurboHttpResponse)> captured_complete;

  auto executor = std::make_unique<TurboHttpExecutor>(
      session_manager,
      [&](ValidatedCurlRequest /*req*/,
          std::shared_ptr<CurlRequestContext> ctx,
          std::function<void(TurboHttpResponse)> on_complete) {
        captured_ctx = std::move(ctx);
        captured_complete = std::move(on_complete);
      });

  FlutterTurboFetchPlugin plugin(std::move(executor));

  const int64_t timeout_ms = 5000;
  TurboHttpRequest req("test-plugin-req", "https://example.com/api", "GET", {},
                       nullptr, &timeout_ms, &timeout_ms, &timeout_ms, true,
                       false, nullptr);

  std::atomic<int> callback_count{0};
  std::string observed_error;
  plugin.Execute(req, [&](const TurboHttpResponse& res) {
    callback_count.fetch_add(1);
    if (res.error_code() != nullptr) {
      observed_error = *res.error_code();
    }
  });

  ASSERT_NE(nullptr, captured_ctx.get());
  plugin.CancelRequest("test-plugin-req");
  ASSERT_TRUE(captured_ctx->is_canceled.load());

  captured_complete(MakeCancelResponse());
  ASSERT_EQ(1, callback_count.load());
  ASSERT_EQ(std::string(TurboErrorCodes::kCancel), observed_error);

  plugin.Shutdown();
}

TURBO_TEST(FlutterTurboFetchPlugin_Shutdown_CleansUpExecutorAndOwnedSessionSafely) {
  FlutterTurboFetchPlugin plugin;

  // Shutdown before any requests, then Execute after Shutdown must return cancel.
  plugin.Shutdown();

  const int64_t timeout_ms = 5000;
  TurboHttpRequest req("test-plugin-shutdown", "https://example.com/api", "GET",
                       {}, nullptr, &timeout_ms, &timeout_ms, &timeout_ms, true,
                       false, nullptr);

  std::atomic<int> callback_count{0};
  plugin.Execute(req, [&](const TurboHttpResponse& res) {
    if (res.error_code() != nullptr &&
        *res.error_code() == TurboErrorCodes::kCancel) {
      callback_count.fetch_add(1);
    }
  });

  ASSERT_EQ(1, callback_count.load());

  // Invalid request after Shutdown must also return cancel (shutdown precedes
  // pre-validation).
  TurboHttpRequest invalid_req("", "ftp://invalid.example.com", "BAD METHOD",
                               {}, nullptr, &timeout_ms, &timeout_ms,
                               &timeout_ms, true, false, nullptr);
  plugin.Execute(invalid_req, [&](const TurboHttpResponse& res) {
    if (res.error_code() != nullptr &&
        *res.error_code() == TurboErrorCodes::kCancel) {
      callback_count.fetch_add(1);
    }
  });
  ASSERT_EQ(2, callback_count.load());

  // Repeated Shutdown must be idempotent and safe.
  plugin.Shutdown();
}

TURBO_TEST(
    FlutterTurboFetchPlugin_ReentrantShutdown_FromCompletionCallback_DoesNotUafOrTerminate) {
  LoopbackHttpServer server([](const RecordedHttpRequest& /*req*/) {
    return std::string(
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 2\r\n"
        "Connection: close\r\n"
        "\r\n"
        "ok");
  });

  FlutterTurboFetchPlugin plugin;

  std::mutex mtx;
  std::condition_variable cv;
  bool callback_done = false;
  std::atomic<int> callback_count{0};

  TurboHttpRequest req("plugin-reentrant-shutdown", server.Url("/ok"), "GET");
  plugin.Execute(req, [&](const TurboHttpResponse& res) {
    callback_count.fetch_add(1);
    ASSERT_EQ(nullptr, res.error_code());
    // Reentrant Shutdown() on the event-loop thread must neither self-join nor
    // call curl_multi_cleanup() while the event loop is still active.
    plugin.Shutdown();
    {
      std::lock_guard<std::mutex> lock(mtx);
      callback_done = true;
      cv.notify_one();
    }
  });

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return callback_done; }));
  }

  // External Shutdown() completes event-loop join and CURLM cleanup cleanly.
  plugin.Shutdown();
  ASSERT_EQ(1, callback_count.load());
  server.Stop();
}

TURBO_TEST(FlutterTurboFetchPlugin_NullExecutor_FailsClosedSafely) {
  FlutterTurboFetchPlugin plugin(std::unique_ptr<TurboHttpExecutor>(nullptr));

  std::atomic<int> callback_count{0};
  std::string observed_error;
  TurboHttpRequest req("null-exec-1", "https://example.com/api", "GET");
  plugin.Execute(req, [&](const TurboHttpResponse& res) {
    callback_count.fetch_add(1);
    if (res.error_code() != nullptr) {
      observed_error = *res.error_code();
    }
  });
  ASSERT_EQ(1, callback_count.load());
  ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), observed_error);

  observed_error.clear();
  plugin.Execute(TurboHttpRequest("null-exec-2", "https://example.com/api", "GET"),
                 [&](const TurboHttpResponse& res) {
                   callback_count.fetch_add(1);
                   if (res.error_code() != nullptr) {
                     observed_error = *res.error_code();
                   }
                 });
  ASSERT_EQ(2, callback_count.load());
  ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), observed_error);

  // CancelRequest and Shutdown must be safe no-ops without dereferencing nullptr.
  plugin.CancelRequest("null-exec-1");
  plugin.Shutdown();
}

}  // namespace test
}  // namespace flutter_turbo_fetch

int main() {
  // Prevent ambient proxy environment variables from hijacking loopback tests.
  ::setenv("NO_PROXY", "127.0.0.1,localhost,::1", 1);
  ::setenv("no_proxy", "127.0.0.1,localhost,::1", 1);
  return flutter_turbo_fetch::test::RunAllTests();
}
