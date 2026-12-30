// Include the public C API header BEFORE <curl/curl.h> to verify at compile
// time that it does not depend on or pull in libcurl headers.
#include "include/flutter_turbo_fetch/flutter_turbo_fetch_plugin.h"

#include <arpa/inet.h>
#include <curl/curl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "curl_configurator_registry.h"
#include "curl_helpers.h"
#include "curl_transport.h"
#include "test/loopback_http_server.h"
#include "test/test_assertions.h"
#include "turbo_http_executor.h"
#include "turbo_session_manager.h"

static_assert(std::is_same_v<CURL*, TurboCurlHandle>,
              "TurboCurlHandle must be identical to libcurl CURL*.");

namespace flutter_turbo_fetch {
namespace test {

namespace {

class ScopedCurlConfiguratorReset {
 public:
  ScopedCurlConfiguratorReset() {
    CurlConfiguratorRegistry::ResetForTesting();
  }
  ~ScopedCurlConfiguratorReset() {
    CurlConfiguratorRegistry::ResetForTesting();
  }

  ScopedCurlConfiguratorReset(const ScopedCurlConfiguratorReset&) = delete;
  ScopedCurlConfiguratorReset& operator=(const ScopedCurlConfiguratorReset&) =
      delete;
};

TurboHttpRequest MakeConfiguratorRequest(
    const std::string& request_id = "cfg-req",
    const std::string& url = "https://example.com:8443/v1/items?a=1",
    const std::string& method = "GET",
    bool follow_redirects = true,
    bool allow_bad_certificates = false,
    std::optional<int64_t> connect_timeout_ms = std::nullopt,
    std::optional<int64_t> send_timeout_ms = std::nullopt,
    std::optional<int64_t> receive_timeout_ms = std::nullopt) {
  return TurboHttpRequest(
      request_id, url, method, std::unordered_map<std::string, std::string>{},
      nullptr,
      connect_timeout_ms.has_value() ? &(*connect_timeout_ms) : nullptr,
      receive_timeout_ms.has_value() ? &(*receive_timeout_ms) : nullptr,
      send_timeout_ms.has_value() ? &(*send_timeout_ms) : nullptr,
      follow_redirects, allow_bad_certificates, nullptr);
}

TurboHttpResponse ExecuteSyncForConfiguratorTest(
    TurboHttpExecutor& executor,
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
  return std::move(*result_opt);
}

bool NoOpRequestConfigurator(TurboCurlHandle /*easy_handle*/,
                             const TurboCurlRequestInfo* /*request_info*/,
                             void* /*user_data*/) {
  return true;
}

size_t DummyCorruptWriteCallback(char* /*ptr*/,
                                 size_t /*size*/,
                                 size_t /*nmemb*/,
                                 void* /*userdata*/) {
  return 0;
}

size_t DummyCorruptHeaderCallback(char* /*buffer*/,
                                  size_t /*size*/,
                                  size_t /*nitems*/,
                                  void* /*userdata*/) {
  return 0;
}

int DummyCorruptXferInfoCallback(void* /*clientp*/,
                                 curl_off_t /*dltotal*/,
                                 curl_off_t /*dlnow*/,
                                 curl_off_t /*ultotal*/,
                                 curl_off_t /*ulnow*/) {
  return 0;
}

}  // namespace

TURBO_TEST(CurlConfigurator_SetBeforeInit_SupportsOverwriteAndNullReset) {
  // Subcase A: Overwriting before initialization uses the latest hook/user_data.
  {
    ScopedCurlConfiguratorReset guard;

    struct CallLog {
      std::atomic<int> hook1_calls{0};
      std::atomic<int> hook2_calls{0};
    } log;

    auto hook1 = [](TurboCurlHandle /*easy_handle*/,
                    const TurboCurlRequestInfo* /*info*/,
                    void* user_data) -> bool {
      static_cast<CallLog*>(user_data)->hook1_calls.fetch_add(1);
      return true;
    };
    auto hook2 = [](TurboCurlHandle /*easy_handle*/,
                    const TurboCurlRequestInfo* /*info*/,
                    void* user_data) -> bool {
      static_cast<CallLog*>(user_data)->hook2_calls.fetch_add(1);
      return false;
    };

    ASSERT_EQ(kTurboCurlOk,
              flutter_turbo_fetch_curl_set_request_configurator(hook1, &log));
    ASSERT_EQ(kTurboCurlOk,
              flutter_turbo_fetch_curl_set_request_configurator(hook2, &log));

    TurboSessionManager manager;
    TurboHttpExecutor executor(manager);

    // Invalid request must fail before initializing the multi handle, keeping
    // registration unlocked.
    auto invalid_res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest("invalid", "ftp://example.com/file"));
    ASSERT_NE(nullptr, invalid_res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kConnectionError),
              *invalid_res.error_code());
    ASSERT_FALSE(CurlConfiguratorRegistry::IsInitialized());

    // First valid request initializes CURLM and invokes hook2 (which aborts
    // before network I/O with unknown).
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest("valid-overwrite"));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), *res.error_code());
    ASSERT_EQ(0, log.hook1_calls.load());
    ASSERT_EQ(1, log.hook2_calls.load());

    executor.Shutdown();
    manager.Shutdown();
  }

  // Subcase B: Resetting with (nullptr, nullptr) before initialization restores
  // default behavior without calling any previous hook.
  {
    ScopedCurlConfiguratorReset guard;

    std::atomic<int> hook_calls{0};
    auto hook = [](TurboCurlHandle /*easy_handle*/,
                   const TurboCurlRequestInfo* /*info*/,
                   void* user_data) -> bool {
      static_cast<std::atomic<int>*>(user_data)->fetch_add(1);
      return false;
    };

    ASSERT_EQ(kTurboCurlOk, flutter_turbo_fetch_curl_set_request_configurator(
                                hook, &hook_calls));
    ASSERT_EQ(kTurboCurlOk, flutter_turbo_fetch_curl_set_request_configurator(
                                nullptr, nullptr));

    LoopbackHttpServer server([](const RecordedHttpRequest& /*req*/) {
      return std::string(
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 2\r\n"
          "Connection: close\r\n"
          "\r\n"
          "ok");
    });

    TurboSessionManager manager;
    TurboHttpExecutor executor(manager);
    auto res = ExecuteSyncForConfiguratorTest(
        executor,
        MakeConfiguratorRequest(
            "reset-ok",
            "http://127.0.0.1:" + std::to_string(server.port()) + "/ping"));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_NE(nullptr, res.status_code());
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
    ASSERT_EQ(0, hook_calls.load());

    executor.Shutdown();
    manager.Shutdown();
    server.Stop();
  }
}

TURBO_TEST(
    CurlConfigurator_NullConfiguratorWithNonNullUserData_ReturnsInvalidArgument) {
  ScopedCurlConfiguratorReset guard;

  int sentinel = 42;
  std::atomic<int> hook_calls{0};
  auto valid_hook = [](TurboCurlHandle /*easy_handle*/,
                       const TurboCurlRequestInfo* /*info*/,
                       void* user_data) -> bool {
    static_cast<std::atomic<int>*>(user_data)->fetch_add(1);
    return true;
  };

  // Before initialization: invalid call must fail without clobbering existing
  // registration.
  ASSERT_EQ(kTurboCurlOk, flutter_turbo_fetch_curl_set_request_configurator(
                              valid_hook, &hook_calls));
  ASSERT_EQ(kTurboCurlInvalidArgument,
            flutter_turbo_fetch_curl_set_request_configurator(nullptr,
                                                              &sentinel));

  const auto entry = CurlConfiguratorRegistry::GetRequestConfigurator();
  ASSERT_EQ(static_cast<TurboCurlRequestConfigurator>(valid_hook), entry.fn);
  ASSERT_EQ(static_cast<void*>(&hook_calls), entry.user_data);

  // After initialization: argument validation still takes precedence and
  // returns kTurboCurlInvalidArgument.
  TurboSessionManager manager;
  ASSERT_NE(nullptr, manager.AcquireMultiHandle());
  ASSERT_TRUE(CurlConfiguratorRegistry::IsInitialized());
  ASSERT_EQ(kTurboCurlInvalidArgument,
            flutter_turbo_fetch_curl_set_request_configurator(nullptr,
                                                              &sentinel));

  manager.Shutdown();
}

TURBO_TEST(
    CurlConfigurator_SetAfterFirstMultiInit_ReturnsAlreadyInitializedAndPersistsAcrossShutdown) {
  ScopedCurlConfiguratorReset guard;

  std::atomic<int> hook_calls{0};
  auto hook = [](TurboCurlHandle easy_handle,
                 const TurboCurlRequestInfo* /*info*/,
                 void* user_data) -> bool {
    static_cast<std::atomic<int>*>(user_data)->fetch_add(1);
    return curl_easy_setopt(easy_handle, CURLOPT_USERAGENT,
                            "TurboPersist/1.0") == CURLE_OK;
  };

  ASSERT_EQ(kTurboCurlOk,
            flutter_turbo_fetch_curl_set_request_configurator(hook, &hook_calls));

  // Constructing TurboSessionManager must not lock registration yet.
  TurboSessionManager manager;
  ASSERT_FALSE(CurlConfiguratorRegistry::IsInitialized());
  ASSERT_EQ(kTurboCurlOk,
            flutter_turbo_fetch_curl_set_request_configurator(hook, &hook_calls));

  // First AcquireMultiHandle locks registration irreversibly for the process.
  CURLM* multi = manager.AcquireMultiHandle();
  ASSERT_NE(nullptr, multi);
  ASSERT_TRUE(CurlConfiguratorRegistry::IsInitialized());

  ASSERT_EQ(kTurboCurlAlreadyInitialized,
            flutter_turbo_fetch_curl_set_request_configurator(
                &NoOpRequestConfigurator, nullptr));
  ASSERT_EQ(kTurboCurlAlreadyInitialized,
            flutter_turbo_fetch_curl_set_request_configurator(nullptr,
                                                              nullptr));

  // Shutdown releases CURLM, yet the one-way lock and registered configurator
  // persist and automatically re-apply after session recreation.
  manager.Shutdown();
  ASSERT_TRUE(manager.IsShutdown());
  ASSERT_TRUE(CurlConfiguratorRegistry::IsInitialized());
  ASSERT_EQ(kTurboCurlAlreadyInitialized,
            flutter_turbo_fetch_curl_set_request_configurator(
                &NoOpRequestConfigurator, nullptr));

  std::mutex req_mtx;
  std::string captured_user_agent;
  LoopbackHttpServer server([&](const RecordedHttpRequest& req) {
    {
      std::lock_guard<std::mutex> lock(req_mtx);
      auto it = req.headers.find("user-agent");
      captured_user_agent = (it != req.headers.end()) ? it->second : "";
    }
    return std::string(
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 2\r\n"
        "Connection: close\r\n"
        "\r\n"
        "ok");
  });

  TurboHttpExecutor executor(manager);
  auto res = ExecuteSyncForConfiguratorTest(
      executor,
      MakeConfiguratorRequest(
          "after-shutdown",
          "http://127.0.0.1:" + std::to_string(server.port()) + "/reapply"));
  ASSERT_EQ(nullptr, res.error_code());
  ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
  ASSERT_EQ(1, hook_calls.load());
  {
    std::lock_guard<std::mutex> lock(req_mtx);
    ASSERT_EQ(std::string("TurboPersist/1.0"), captured_user_agent);
  }

  executor.Shutdown();
  manager.Shutdown();
  server.Stop();
}

TURBO_TEST(
    CurlConfigurator_InFlightScopes_RejectReentrantRegistrationAndRollbackOnInitFailure) {
  ScopedCurlConfiguratorReset guard;

  // Failed MultiInitializationScope (without MarkSucceeded) rejects concurrent
  // writes while in flight, then rolls back to unlocked upon exit.
  {
    CurlConfiguratorRegistry::MultiInitializationScope scope;
    ASSERT_EQ(kTurboCurlAlreadyInitialized,
              flutter_turbo_fetch_curl_set_request_configurator(
                  &NoOpRequestConfigurator, nullptr));
    ASSERT_EQ(kTurboCurlAlreadyInitialized,
              flutter_turbo_fetch_curl_set_request_configurator(nullptr,
                                                                nullptr));
  }
  ASSERT_FALSE(CurlConfiguratorRegistry::IsInitialized());
  ASSERT_EQ(kTurboCurlOk, flutter_turbo_fetch_curl_set_request_configurator(
                              &NoOpRequestConfigurator, nullptr));

  // RequestConfigurationScope also blocks concurrent/reentrant writes while
  // active even if invoked prior to multi-handle lock, then unlocks on exit.
  {
    CurlConfiguratorRegistry::RequestConfigurationScope scope;
    ASSERT_EQ(&NoOpRequestConfigurator, scope.entry().fn);
    ASSERT_EQ(kTurboCurlAlreadyInitialized,
              flutter_turbo_fetch_curl_set_request_configurator(nullptr,
                                                                nullptr));
  }
  ASSERT_FALSE(CurlConfiguratorRegistry::IsInitialized());
  ASSERT_EQ(kTurboCurlOk, flutter_turbo_fetch_curl_set_request_configurator(
                              &NoOpRequestConfigurator, nullptr));

  // Reentrant registration from inside TurboCurlRequestConfigurator must not
  // deadlock and must return kTurboCurlAlreadyInitialized (and invalid-arg
  // precedence for nullptr + non-null user_data).
  struct ReentrantState {
    TurboCurlStatus set_status = kTurboCurlOk;
    TurboCurlStatus reset_status = kTurboCurlOk;
    TurboCurlStatus invalid_status = kTurboCurlOk;
    std::atomic<int> calls{0};
  } state;

  auto reentrant_hook = [](TurboCurlHandle /*easy_handle*/,
                           const TurboCurlRequestInfo* /*info*/,
                           void* user_data) -> bool {
    auto* s = static_cast<ReentrantState*>(user_data);
    int sentinel = 1;
    s->set_status = flutter_turbo_fetch_curl_set_request_configurator(
        &NoOpRequestConfigurator, nullptr);
    s->reset_status =
        flutter_turbo_fetch_curl_set_request_configurator(nullptr, nullptr);
    s->invalid_status =
        flutter_turbo_fetch_curl_set_request_configurator(nullptr, &sentinel);
    s->calls.fetch_add(1);
    return false;
  };

  ASSERT_EQ(kTurboCurlOk, flutter_turbo_fetch_curl_set_request_configurator(
                              reentrant_hook, &state));

  TurboSessionManager manager;
  TurboHttpExecutor executor(manager);
  auto res = ExecuteSyncForConfiguratorTest(
      executor, MakeConfiguratorRequest("reentrant-req"));
  ASSERT_NE(nullptr, res.error_code());
  ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), *res.error_code());
  ASSERT_EQ(1, state.calls.load());
  ASSERT_EQ(kTurboCurlAlreadyInitialized, state.set_status);
  ASSERT_EQ(kTurboCurlAlreadyInitialized, state.reset_status);
  ASSERT_EQ(kTurboCurlInvalidArgument, state.invalid_status);

  executor.Shutdown();
  manager.Shutdown();
}

TURBO_TEST(
    CurlConfigurator_RequestInfo_ProvidesAccurateUtf8MetadataAcrossUrlShapes) {
  ScopedCurlConfiguratorReset guard;

  struct CapturedInfo {
    bool all_pointers_non_null = false;
    size_t struct_size = 0;
    std::string url;
    std::string host;
    uint16_t port = 0;
    bool is_https = false;
    std::string method;
    std::string path_and_query;
  };

  std::mutex mtx;
  std::vector<CapturedInfo> captured;

  auto inspect_hook = [](TurboCurlHandle easy_handle,
                         const TurboCurlRequestInfo* info,
                         void* user_data) -> bool {
    const bool non_null = easy_handle != nullptr && info != nullptr &&
                          info->url != nullptr && info->host != nullptr &&
                          info->method != nullptr &&
                          info->path_and_query != nullptr;

    auto* out =
        static_cast<std::pair<std::mutex*, std::vector<CapturedInfo>*>*>(
            user_data);
    std::lock_guard<std::mutex> lock(*out->first);
    if (non_null) {
      out->second->push_back(CapturedInfo{
          true,
          info->struct_size,
          info->url,
          info->host,
          info->port,
          info->is_https,
          info->method,
          info->path_and_query,
      });
    } else {
      out->second->push_back(CapturedInfo{});
    }
    // Abort before network I/O so metadata inspection is deterministic offline.
    return false;
  };

  auto hook_ctx = std::make_pair(&mtx, &captured);
  ASSERT_EQ(kTurboCurlOk, flutter_turbo_fetch_curl_set_request_configurator(
                              inspect_hook, &hook_ctx));

  TurboSessionManager manager;
  TurboHttpExecutor executor(manager);

  struct Case {
    std::string url;
    std::string expected_url;
    std::string method;
    std::string expected_method;
    std::string expected_host;
    uint16_t expected_port;
    bool expected_is_https;
    std::string expected_path_and_query;
  };

  const std::vector<Case> cases = {
      {"https://example.com:8443/v1/items?a=1&b=2#frag",
       "https://example.com:8443/v1/items?a=1&b=2", "post", "POST",
       "example.com", 8443, true, "/v1/items?a=1&b=2"},
      {"http://localhost", "http://localhost", "get", "GET", "localhost", 80,
       false, "/"},
      {"https://api.example.com?token=abc#sec",
       "https://api.example.com?token=abc", "delete", "DELETE",
       "api.example.com", 443, true, "/?token=abc"},
      {"https://[::1]:9443/ipv6/path?q=1", "https://[::1]:9443/ipv6/path?q=1",
       "put", "PUT", "[::1]", 9443, true, "/ipv6/path?q=1"},
      {"http://[::1]/plain", "http://[::1]/plain", "HEAD", "HEAD", "[::1]", 80,
       false, "/plain"},
  };

  for (size_t i = 0; i < cases.size(); ++i) {
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest("meta-" + std::to_string(i),
                                          cases[i].url, cases[i].method));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), *res.error_code());
  }

  ASSERT_EQ(cases.size(), captured.size());
  for (size_t i = 0; i < cases.size(); ++i) {
    ASSERT_TRUE(captured[i].all_pointers_non_null);
    ASSERT_EQ(sizeof(TurboCurlRequestInfo), captured[i].struct_size);
    ASSERT_EQ(cases[i].expected_url, captured[i].url);
    ASSERT_EQ(cases[i].expected_host, captured[i].host);
    ASSERT_EQ(cases[i].expected_port, captured[i].port);
    ASSERT_EQ(cases[i].expected_is_https, captured[i].is_https);
    ASSERT_EQ(cases[i].expected_method, captured[i].method);
    ASSERT_EQ(cases[i].expected_path_and_query, captured[i].path_and_query);
  }

  executor.Shutdown();
  manager.Shutdown();
}

TURBO_TEST(
    CurlConfigurator_Loopback_AppliesCustomOptionsAndEnforcesPluginInvariants) {
  ScopedCurlConfiguratorReset guard;

  std::mutex req_mtx;
  std::string last_user_agent;
  std::mutex slow_mtx;
  std::condition_variable slow_cv;
  bool release_slow = false;
  LoopbackHttpServer server([&](int client_fd, const RecordedHttpRequest& req) {
    {
      std::lock_guard<std::mutex> lock(req_mtx);
      auto it = req.headers.find("user-agent");
      last_user_agent = (it != req.headers.end()) ? it->second : "";
    }
    if (req.method == "GET" && req.target == "/custom") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 OK\r\n"
          "X-Echo: preserved\r\n"
          "Content-Length: 5\r\n"
          "Connection: close\r\n"
          "\r\n"
          "hello");
    } else if (req.method == "GET" && req.target == "/redir-stop") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: /custom\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.method == "GET" && req.target == "/redir-file") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: file:///etc/hosts\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.method == "GET" && req.target == "/redir-hop1") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: /redir-hop2\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.method == "GET" && req.target == "/redir-hop2") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: /custom\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.method == "GET" && req.target == "/slow") {
      std::unique_lock<std::mutex> lock(slow_mtx);
      slow_cv.wait_for(lock, std::chrono::seconds(2),
                       [&] { return release_slow; });
    }
  });

  // This hook intentionally applies custom options (User-Agent, MAXREDIRS=1)
  // AND attempts to subvert mandatory plugin invariants (FOLLOWLOCATION=1,
  // REDIR_PROTOCOLS=all/file, corrupted WRITE/HEADER/XFERINFO callbacks,
  // NOPROGRESS=1) so we can verify the plugin enforces invariants after the
  // configurator returns.
  auto adversarial_hook = [](TurboCurlHandle easy_handle,
                             const TurboCurlRequestInfo* info,
                             void* /*user_data*/) -> bool {
    if (curl_easy_setopt(easy_handle, CURLOPT_USERAGENT,
                         "TurboCurlCustom/2.0") != CURLE_OK) {
      return false;
    }
    if (std::strcmp(info->path_and_query, "/redir-hop1") == 0) {
      curl_easy_setopt(easy_handle, CURLOPT_MAXREDIRS, 1L);
    }
    // Attempt to override plugin-protected options:
    curl_easy_setopt(easy_handle, CURLOPT_FOLLOWLOCATION, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(easy_handle, CURLOPT_REDIR_PROTOCOLS_STR, "all");
#else
    curl_easy_setopt(easy_handle, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_ALL);
#endif
    curl_easy_setopt(easy_handle, CURLOPT_WRITEFUNCTION,
                     &DummyCorruptWriteCallback);
    curl_easy_setopt(easy_handle, CURLOPT_WRITEDATA, nullptr);
    curl_easy_setopt(easy_handle, CURLOPT_HEADERFUNCTION,
                     &DummyCorruptHeaderCallback);
    curl_easy_setopt(easy_handle, CURLOPT_HEADERDATA, nullptr);
    curl_easy_setopt(easy_handle, CURLOPT_XFERINFOFUNCTION,
                     &DummyCorruptXferInfoCallback);
    curl_easy_setopt(easy_handle, CURLOPT_XFERINFODATA, nullptr);
    curl_easy_setopt(easy_handle, CURLOPT_NOPROGRESS, 1L);
    return true;
  };

  ASSERT_EQ(kTurboCurlOk, flutter_turbo_fetch_curl_set_request_configurator(
                              adversarial_hook, nullptr));

  const std::string base = "http://127.0.0.1:" + std::to_string(server.port());
  TurboSessionManager manager;
  TurboHttpExecutor executor(manager);

  // 1. Custom User-Agent takes effect while internal WRITE/HEADER callbacks
  //    remain protected and deliver headers + body intact.
  {
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest("inv-custom", base + "/custom"));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
    ASSERT_EQ(std::string("preserved"), res.headers().at("x-echo")[0]);
    ASSERT_EQ(std::vector<uint8_t>({'h', 'e', 'l', 'l', 'o'}), *res.body());
    std::lock_guard<std::mutex> lock(req_mtx);
    ASSERT_EQ(std::string("TurboCurlCustom/2.0"), last_user_agent);
  }

  // 2. followRedirects == false overrides CURLOPT_FOLLOWLOCATION = 1L set by
  //    the configurator.
  {
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest("inv-noredir", base + "/redir-stop",
                                          "GET", /*follow_redirects=*/false));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_EQ(static_cast<int64_t>(302), *res.status_code());
    ASSERT_EQ(std::string("/custom"), res.headers().at("location")[0]);
  }

  // 3. Redirect scheme restriction (http/https only) overrides the hook's
  //    attempt to enable all redirect protocols.
  {
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest("inv-scheme", base + "/redir-file",
                                          "GET", /*follow_redirects=*/true));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kConnectionError),
              *res.error_code());
  }

  // 4. Custom non-invariant option (CURLOPT_MAXREDIRS = 1L) overrides the
  //    plugin's 20L default and triggers too-many-redirects (connectionError).
  {
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest("inv-maxredirs", base + "/redir-hop1",
                                          "GET", /*follow_redirects=*/true));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kConnectionError),
              *res.error_code());
  }

  // 5. Phase receiveTimeout still triggers even when the configurator tries to
  //    disable progress callbacks (CURLOPT_NOPROGRESS = 1L) and overwrite
  //    CURLOPT_XFERINFOFUNCTION.
  {
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest(
                      "inv-xferinfo", base + "/slow", "GET",
                      /*follow_redirects=*/true,
                      /*allow_bad_certificates=*/false,
                      /*connect_timeout_ms=*/std::nullopt,
                      /*send_timeout_ms=*/std::nullopt,
                      /*receive_timeout_ms=*/100));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kReceiveTimeout), *res.error_code());
  }

  {
    std::lock_guard<std::mutex> lock(slow_mtx);
    release_slow = true;
    slow_cv.notify_all();
  }

  executor.Shutdown();
  manager.Shutdown();
  server.Stop();
}

TURBO_TEST(
    CurlConfigurator_FailureAndExceptions_AbortBeforeSendWithUnknownAndDiscardHandle) {
  ScopedCurlConfiguratorReset guard;

  std::atomic<int> server_hits{0};
  std::mutex req_mtx;
  std::string captured_user_agent;
  LoopbackHttpServer server([&](const RecordedHttpRequest& req) {
    server_hits.fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(req_mtx);
      auto it = req.headers.find("user-agent");
      captured_user_agent = (it != req.headers.end()) ? it->second : "";
    }
    return std::string(
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 2\r\n"
        "Connection: close\r\n"
        "\r\n"
        "ok");
  });

  enum class Mode { kReturnFalse, kThrowStdException, kThrowUnknown, kSucceed };
  std::atomic<Mode> mode{Mode::kReturnFalse};

  auto hook = [](TurboCurlHandle easy_handle,
                 const TurboCurlRequestInfo* /*info*/,
                 void* user_data) -> bool {
    switch (static_cast<std::atomic<Mode>*>(user_data)->load()) {
      case Mode::kReturnFalse:
        // Mutate an option before failing to ensure failed handles are cleaned
        // up rather than returned dirty to the easy handle pool.
        curl_easy_setopt(easy_handle, CURLOPT_USERAGENT, "ShouldNotLeak/0.0");
        return false;
      case Mode::kThrowStdException:
        curl_easy_setopt(easy_handle, CURLOPT_USERAGENT, "ShouldNotLeak/0.0");
        throw std::runtime_error("simulated configurator std::exception");
      case Mode::kThrowUnknown:
        curl_easy_setopt(easy_handle, CURLOPT_USERAGENT, "ShouldNotLeak/0.0");
        throw 12345;
      case Mode::kSucceed:
        // Intentionally do not set CURLOPT_USERAGENT so any leaked state from
        // failed handles would show up in the server-side request check.
        return true;
    }
    return false;
  };

  ASSERT_EQ(kTurboCurlOk,
            flutter_turbo_fetch_curl_set_request_configurator(hook, &mode));

  const std::string url =
      "http://127.0.0.1:" + std::to_string(server.port()) + "/check";
  TurboSessionManager manager;
  TurboHttpExecutor executor(manager);

  // 1. Returning false aborts before network I/O with unknown error.
  {
    mode.store(Mode::kReturnFalse);
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest("fail-false", url));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), *res.error_code());
    ASSERT_NE(nullptr, res.error_message());
    ASSERT_TRUE(res.error_message()->find("false") != std::string::npos);
    ASSERT_EQ(0, server_hits.load());
  }

  // 2. Throwing std::exception is caught and converted to unknown error.
  {
    mode.store(Mode::kThrowStdException);
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest("fail-std-exc", url));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), *res.error_code());
    ASSERT_NE(nullptr, res.error_message());
    ASSERT_TRUE(res.error_message()->find("simulated configurator") !=
                std::string::npos);
    ASSERT_EQ(0, server_hits.load());
  }

  // 3. Throwing non-std::exception is caught and converted to unknown error.
  {
    mode.store(Mode::kThrowUnknown);
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest("fail-unknown-exc", url));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kUnknown), *res.error_code());
    ASSERT_EQ(0, server_hits.load());
  }

  // 4. Subsequent request succeeds cleanly on a fresh easy handle without any
  //    leaked User-Agent state from the aborted handles.
  {
    mode.store(Mode::kSucceed);
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest("recover-ok", url));
    ASSERT_EQ(nullptr, res.error_code());
    ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());
    ASSERT_EQ(1, server_hits.load());
    std::lock_guard<std::mutex> lock(req_mtx);
    ASSERT_TRUE(captured_user_agent.find("ShouldNotLeak/0.0") ==
                std::string::npos);
  }

  executor.Shutdown();
  manager.Shutdown();
  server.Stop();
}

TURBO_TEST(
    CurlConfigurator_PreCanceledRequestContext_SkipsConfiguratorAndReturnsCancel) {
  ScopedCurlConfiguratorReset guard;

  std::atomic<int> hook_calls{0};
  auto hook = [](TurboCurlHandle /*easy_handle*/,
                 const TurboCurlRequestInfo* /*info*/,
                 void* user_data) -> bool {
    static_cast<std::atomic<int>*>(user_data)->fetch_add(1);
    return true;
  };

  ASSERT_EQ(kTurboCurlOk,
            flutter_turbo_fetch_curl_set_request_configurator(hook, &hook_calls));

  TurboSessionManager manager;
  CurlMultiTransport transport(manager);

  ValidatedCurlRequest validated;
  std::string err;
  ASSERT_TRUE(ValidateCurlRequest(MakeConfiguratorRequest("pre-cancel"),
                                  &validated, &err));

  auto ctx = std::make_shared<CurlRequestContext>();
  ctx->is_canceled.store(true, std::memory_order_release);

  std::mutex mtx;
  std::condition_variable cv;
  std::optional<TurboHttpResponse> result_opt;
  bool should_wakeup = false;

  ASSERT_TRUE(transport.Enqueue(
      std::move(validated), ctx,
      [&](TurboHttpResponse res) {
        {
          std::lock_guard<std::mutex> lock(mtx);
          result_opt = std::move(res);
          cv.notify_one();
        }
      },
      &should_wakeup));
  if (should_wakeup) {
    transport.Wakeup();
  }

  std::unique_lock<std::mutex> lock(mtx);
  ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                          [&] { return result_opt.has_value(); }));
  ASSERT_NE(nullptr, result_opt->error_code());
  ASSERT_EQ(std::string(TurboErrorCodes::kCancel), *result_opt->error_code());
  ASSERT_EQ(0, hook_calls.load());
  // Pre-canceled request must NOT acquire CURLM or irreversibly lock registry.
  ASSERT_FALSE(CurlConfiguratorRegistry::IsInitialized());

  transport.Shutdown();
  manager.Shutdown();
}

TURBO_TEST(
    CurlConfigurator_ConcurrentInitAndRegistration_IsThreadSafeAndFailClosed) {
  ScopedCurlConfiguratorReset guard;

  LoopbackHttpServer server([](const RecordedHttpRequest& /*req*/) {
    return std::string(
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 2\r\n"
        "Connection: close\r\n"
        "\r\n"
        "ok");
  });

  const std::string url =
      "http://127.0.0.1:" + std::to_string(server.port()) + "/concurrent";
  TurboSessionManager manager;
  TurboHttpExecutor executor(manager);

  constexpr int kRequestThreads = 4;
  constexpr int kRegisterThreads = 4;
  constexpr int kRegisterIterations = 32;

  std::mutex start_mtx;
  std::condition_variable start_cv;
  bool start = false;

  std::atomic<int> ok_responses{0};
  std::atomic<int> unexpected_statuses{0};

  std::vector<std::thread> threads;
  threads.reserve(kRequestThreads + kRegisterThreads);

  for (int t = 0; t < kRequestThreads; ++t) {
    threads.emplace_back([&, t]() {
      {
        std::unique_lock<std::mutex> lock(start_mtx);
        start_cv.wait(lock, [&] { return start; });
      }
      std::mutex req_done_mtx;
      std::condition_variable req_done_cv;
      std::optional<TurboHttpResponse> result_opt;
      executor.Execute(
          MakeConfiguratorRequest("conc-req-" + std::to_string(t), url),
          [&](TurboHttpResponse response) {
            {
              std::lock_guard<std::mutex> lock(req_done_mtx);
              result_opt = std::move(response);
              req_done_cv.notify_one();
            }
          });
      std::unique_lock<std::mutex> lock(req_done_mtx);
      if (req_done_cv.wait_for(lock, std::chrono::seconds(5),
                               [&] { return result_opt.has_value(); }) &&
          result_opt->error_code() == nullptr &&
          result_opt->status_code() != nullptr &&
          *result_opt->status_code() == 200) {
        ok_responses.fetch_add(1);
      }
    });
  }

  for (int t = 0; t < kRegisterThreads; ++t) {
    threads.emplace_back([&]() {
      {
        std::unique_lock<std::mutex> lock(start_mtx);
        start_cv.wait(lock, [&] { return start; });
      }
      for (int i = 0; i < kRegisterIterations; ++i) {
        const TurboCurlStatus status =
            (i % 2 == 0)
                ? flutter_turbo_fetch_curl_set_request_configurator(
                      &NoOpRequestConfigurator, nullptr)
                : flutter_turbo_fetch_curl_set_request_configurator(nullptr,
                                                                    nullptr);
        if (status != kTurboCurlOk && status != kTurboCurlAlreadyInitialized) {
          unexpected_statuses.fetch_add(1);
        }
      }
    });
  }

  {
    std::lock_guard<std::mutex> lock(start_mtx);
    start = true;
    start_cv.notify_all();
  }

  for (auto& th : threads) {
    th.join();
  }

  ASSERT_EQ(kRequestThreads, ok_responses.load());
  ASSERT_EQ(0, unexpected_statuses.load());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
  ASSERT_TRUE(CurlConfiguratorRegistry::IsInitialized());
  ASSERT_EQ(kTurboCurlAlreadyInitialized,
            flutter_turbo_fetch_curl_set_request_configurator(
                &NoOpRequestConfigurator, nullptr));

  executor.Shutdown();
  manager.Shutdown();
  server.Stop();
}

TURBO_TEST(
    CurlConfigurator_ReentrantShutdown_FromConfiguratorHook_DoesNotDeadlockOrTerminate) {
  ScopedCurlConfiguratorReset guard;

  struct HookState {
    TurboHttpExecutor* executor = nullptr;
    std::atomic<int> calls{0};
  } hook_state;

  auto hook = [](TurboCurlHandle /*easy_handle*/,
                 const TurboCurlRequestInfo* /*info*/,
                 void* user_data) -> bool {
    auto* state = static_cast<HookState*>(user_data);
    state->calls.fetch_add(1);
    state->executor->Shutdown();  // Reentrant on event-loop thread.
    return false;
  };

  ASSERT_EQ(kTurboCurlOk, flutter_turbo_fetch_curl_set_request_configurator(
                              hook, &hook_state));

  TurboSessionManager manager;
  TurboHttpExecutor executor(manager);
  hook_state.executor = &executor;

  auto res = ExecuteSyncForConfiguratorTest(
      executor, MakeConfiguratorRequest("reentrant-hook-shutdown"));
  ASSERT_NE(nullptr, res.error_code());
  // Reentrant Shutdown() sets canceled before hook returns false; cancel takes
  // precedence over unknown (native-layer.md §5.1).
  ASSERT_EQ(std::string(TurboErrorCodes::kCancel), *res.error_code());
  ASSERT_EQ(1, hook_state.calls.load());

  // External Shutdown() completes final join cleanly.
  executor.Shutdown();
  manager.Shutdown();
}

TURBO_TEST(
    CurlConfigurator_ConnectTimeoutZeroOrNegative_OverridesHookConnectTimeout) {
  ScopedCurlConfiguratorReset guard;

  // Raw TCP listener that accepts an HTTPS connection and stalls the TLS
  // handshake (stays inside libcurl's CONNECTTIMEOUT_MS phase) for 150ms
  // before closing the socket:
  // 1) connectTimeoutMs == null inherits the hook's CURLOPT_CONNECTTIMEOUT_MS
  //    = 30L and deterministically fails with connectionTimeout;
  // 2) connectTimeoutMs <= 0 explicitly resets CURLOPT_CONNECTTIMEOUT_MS to 0L
  //    and disables the plugin connect timer, so the transfer does NOT time out
  //    at 30ms and instead waits until the server closes at ~150ms.
  int tls_listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_TRUE(tls_listen_fd >= 0);
  int opt = 1;
  ::setsockopt(tls_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
  timeval accept_tv{};
  accept_tv.tv_sec = 5;
  accept_tv.tv_usec = 0;
  ::setsockopt(tls_listen_fd, SOL_SOCKET, SO_RCVTIMEO, &accept_tv,
               sizeof(accept_tv));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  ASSERT_EQ(0, ::bind(tls_listen_fd, reinterpret_cast<const sockaddr*>(&addr),
                      sizeof(addr)));
  socklen_t addr_len = sizeof(addr);
  ASSERT_EQ(0, ::getsockname(tls_listen_fd,
                             reinterpret_cast<sockaddr*>(&addr), &addr_len));
  const uint16_t tls_port = ntohs(addr.sin_port);
  ASSERT_EQ(0, ::listen(tls_listen_fd, 8));

  std::atomic<bool> stop_tls_server{false};
  std::thread tls_stall_thread([&]() {
    while (!stop_tls_server.load(std::memory_order_acquire)) {
      int client_fd = ::accept(tls_listen_fd, nullptr, nullptr);
      if (client_fd < 0) {
        break;
      }
      if (stop_tls_server.load(std::memory_order_acquire)) {
        ::close(client_fd);
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      ::shutdown(client_fd, SHUT_RDWR);
      ::close(client_fd);
    }
    ::close(tls_listen_fd);
  });

  // RAII guard ensures tls_stall_thread is always woken and joined even if an
  // assertion throws early, avoiding std::terminate().
  struct TlsServerJoinGuard {
    std::atomic<bool>& stop_flag;
    uint16_t port;
    std::thread& thread;
    ~TlsServerJoinGuard() {
      stop_flag.store(true, std::memory_order_release);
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
  } tls_guard{stop_tls_server, tls_port, tls_stall_thread};

  LoopbackHttpServer http_server([](const RecordedHttpRequest& /*req*/) {
    return std::string(
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 2\r\n"
        "Connection: close\r\n"
        "\r\n"
        "ok");
  });

  auto hook = [](TurboCurlHandle easy_handle,
                 const TurboCurlRequestInfo* /*info*/,
                 void* /*user_data*/) -> bool {
    return curl_easy_setopt(easy_handle, CURLOPT_CONNECTTIMEOUT_MS, 30L) ==
           CURLE_OK;
  };

  ASSERT_EQ(kTurboCurlOk,
            flutter_turbo_fetch_curl_set_request_configurator(hook, nullptr));

  TurboSessionManager manager;
  TurboHttpExecutor executor(manager);

  const std::string tls_url =
      "https://127.0.0.1:" + std::to_string(tls_port) + "/tls-stall";

  // Proof step 1: without explicit connectTimeoutMs, hook's 30ms fires during
  // the stalled TLS handshake.
  {
    auto res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest(
                      "ct-hook-fires", tls_url, "GET",
                      /*follow_redirects=*/true,
                      /*allow_bad_certificates=*/false,
                      /*connect_timeout_ms=*/std::nullopt));
    ASSERT_NE(nullptr, res.error_code());
    ASSERT_EQ(std::string(TurboErrorCodes::kConnectionTimeout),
              *res.error_code());
  }

  // Proof step 2: explicit 0 or negative resets CURLOPT_CONNECTTIMEOUT_MS=0L,
  // so the 30ms hook timeout no longer fires (waits until server close at ~150ms),
  // and normal HTTP requests still succeed with 200 OK.
  for (int64_t ct : {int64_t{0}, int64_t{-5}}) {
    const auto start = std::chrono::steady_clock::now();
    auto tls_res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest(
                      "ct-reset-tls-" + std::to_string(ct), tls_url, "GET",
                      /*follow_redirects=*/true,
                      /*allow_bad_certificates=*/false,
                      /*connect_timeout_ms=*/ct));
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count();
    ASSERT_NE(nullptr, tls_res.error_code());
    ASSERT_NE(std::string(TurboErrorCodes::kConnectionTimeout),
              *tls_res.error_code());
    ASSERT_TRUE(elapsed_ms >= 100);

    auto http_res = ExecuteSyncForConfiguratorTest(
        executor, MakeConfiguratorRequest(
                      "ct-reset-http-" + std::to_string(ct),
                      http_server.Url("/ok"), "GET",
                      /*follow_redirects=*/true,
                      /*allow_bad_certificates=*/false,
                      /*connect_timeout_ms=*/ct));
    ASSERT_EQ(nullptr, http_res.error_code());
    ASSERT_EQ(static_cast<int64_t>(200), *http_res.status_code());
  }

  executor.Shutdown();
  manager.Shutdown();
  http_server.Stop();
}

TURBO_TEST(
    CurlConfigurator_SlowHook_DoesNotConsumeConnectTimeoutOfCurrentOrNextRequest) {
  ScopedCurlConfiguratorReset guard;

  LoopbackHttpServer server([](const RecordedHttpRequest& /*req*/) {
    return std::string(
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 2\r\n"
        "Connection: close\r\n"
        "\r\n"
        "ok");
  });

  // Simulate a slow configurator hook (~120ms) on the first request; a request
  // with connectTimeoutMs = 80ms must measure its start_time AFTER the hook
  // completes rather than from a pre-hook batch_now timestamp.
  auto slow_hook = [](TurboCurlHandle /*easy_handle*/,
                      const TurboCurlRequestInfo* /*info*/,
                      void* /*user_data*/) -> bool {
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    return true;
  };

  ASSERT_EQ(kTurboCurlOk, flutter_turbo_fetch_curl_set_request_configurator(
                              slow_hook, nullptr));

  TurboSessionManager manager;
  TurboHttpExecutor executor(manager);

  auto res = ExecuteSyncForConfiguratorTest(
      executor, MakeConfiguratorRequest(
                    "slow-hook-ct", server.Url("/ok"), "GET",
                    /*follow_redirects=*/true,
                    /*allow_bad_certificates=*/false,
                    /*connect_timeout_ms=*/80));
  ASSERT_EQ(nullptr, res.error_code());
  ASSERT_EQ(static_cast<int64_t>(200), *res.status_code());

  executor.Shutdown();
  manager.Shutdown();
  server.Stop();
}

TURBO_TEST(
    CurlConfigurator_RedirectHop2BodyTimeoutWithHookTimeoutMs_ClassifiesAsReceiveTimeout) {
  ScopedCurlConfiguratorReset guard;

  std::mutex stall_mtx;
  std::condition_variable stall_cv;
  bool release_stall = false;

  LoopbackHttpServer server([&](int client_fd,
                                const RecordedHttpRequest& req) {
    if (req.target == "/hop1") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 302 Found\r\n"
          "Location: /hop2-body-stall\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n"
          "\r\n");
    } else if (req.target == "/hop2-body-stall") {
      LoopbackHttpServer::SendAll(
          client_fd,
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 100\r\n"
          "Connection: close\r\n"
          "\r\n"
          "hi");
      std::unique_lock<std::mutex> lock(stall_mtx);
      stall_cv.wait_for(lock, std::chrono::seconds(5),
                        [&] { return release_stall; });
    }
  });

  // Configurator sets CURLOPT_TIMEOUT_MS = 150L while Dio timeouts are all
  // unset (XferInfoCallback disabled). Because hop 2 already delivered 200 OK
  // headers and stalled mid-body, the timeout must classify as receiveTimeout
  // rather than being overwritten to connectionTimeout.
  auto hook = [](TurboCurlHandle easy_handle,
                 const TurboCurlRequestInfo* /*info*/,
                 void* /*user_data*/) -> bool {
    return curl_easy_setopt(easy_handle, CURLOPT_TIMEOUT_MS, 150L) == CURLE_OK;
  };

  ASSERT_EQ(kTurboCurlOk,
            flutter_turbo_fetch_curl_set_request_configurator(hook, nullptr));

  TurboSessionManager manager;
  TurboHttpExecutor executor(manager);

  auto res = ExecuteSyncForConfiguratorTest(
      executor, MakeConfiguratorRequest("hook-redir-body-timeout",
                                        server.Url("/hop1"), "GET"));
  ASSERT_NE(nullptr, res.error_code());
  ASSERT_EQ(std::string(TurboErrorCodes::kReceiveTimeout), *res.error_code());

  {
    std::lock_guard<std::mutex> lock(stall_mtx);
    release_stall = true;
    stall_cv.notify_all();
  }
  executor.Shutdown();
  manager.Shutdown();
  server.Stop();
}

}  // namespace test
}  // namespace flutter_turbo_fetch
