// Include the public C API header BEFORE <windows.h> and <winhttp.h> to
// verify at compile time that it does not depend on or pollute WinSDK headers.
#include "include/flutter_turbo_fetch/flutter_turbo_fetch_plugin_c_api.h"

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cwchar>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "test/loopback_http_server.h"
#include "test/test_assertions.h"
#include "turbo_http_executor.h"
#include "turbo_session_manager.h"
#include "winhttp_configurator_registry.h"
#include "winhttp_helpers.h"
#include "winhttp_transport.h"

static_assert(std::is_same_v<HINTERNET, TurboWinHttpHandle>,
              "TurboWinHttpHandle must be identical to WinHTTP HINTERNET.");

namespace flutter_turbo_fetch {
namespace test {

namespace {

class ScopedConfiguratorReset {
 public:
  ScopedConfiguratorReset() { WinHttpConfiguratorRegistry::ResetForTesting(); }
  ~ScopedConfiguratorReset() { WinHttpConfiguratorRegistry::ResetForTesting(); }

  ScopedConfiguratorReset(const ScopedConfiguratorReset&) = delete;
  ScopedConfiguratorReset& operator=(const ScopedConfiguratorReset&) = delete;
};

TurboHttpRequest MakeTestRequest(
    const std::string& request_id = "cfg-req",
    const std::string& url = "https://example.com:8443/v1/items?a=1",
    const std::string& method = "POST",
    bool follow_redirects = true,
    bool allow_bad_certificates = false,
    std::optional<int64_t> connect_timeout_ms = std::nullopt,
    std::optional<int64_t> send_timeout_ms = std::nullopt,
    std::optional<int64_t> receive_timeout_ms = std::nullopt) {
  return TurboHttpRequest(
      request_id, url, method, flutter::EncodableMap{}, nullptr,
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
    }
    cv.notify_one();
  });

  std::unique_lock<std::mutex> lock(mtx);
  bool finished = cv.wait_for(lock, std::chrono::seconds(15),
                              [&] { return result_opt.has_value(); });
  ASSERT_TRUE(finished);
  ASSERT_EQ(1, call_count.load());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());
  return std::move(*result_opt);
}

bool NoOpSessionConfigurator(TurboWinHttpHandle /*session_handle*/,
                             void* /*user_data*/) {
  return true;
}

bool NoOpRequestConfigurator(TurboWinHttpHandle /*request_handle*/,
                             const TurboWinHttpRequestInfo* /*request_info*/,
                             void* /*user_data*/) {
  return true;
}

bool QueryDwordOption(HINTERNET handle, DWORD option, DWORD* out_value) {
  DWORD size = sizeof(DWORD);
  return WinHttpQueryOption(handle, option, out_value, &size) != FALSE;
}

}  // namespace

TURBO_TEST(
    WinHttpConfigurator_SetBeforeInit_SupportsOverwriteAndIndependentNullReset) {
  // Subcase A: Overwrite both slots, reset session slot to nullptr ->
  // session hook is cleared while overwritten request hook still runs.
  {
    ScopedConfiguratorReset guard;

    struct CallLog {
      int session_calls = 0;
      int request_calls = 0;
      int last_request_tag = 0;
    } log;

    auto session_hook = [](TurboWinHttpHandle /*session_handle*/,
                           void* user_data) -> bool {
      ++static_cast<CallLog*>(user_data)->session_calls;
      return true;
    };

    struct TaggedRequestCtx {
      CallLog* log = nullptr;
      int tag = 0;
    };
    TaggedRequestCtx req_ctx_1{&log, 10};
    TaggedRequestCtx req_ctx_2{&log, 20};

    auto request_hook = [](TurboWinHttpHandle /*request_handle*/,
                           const TurboWinHttpRequestInfo* /*info*/,
                           void* user_data) -> bool {
      auto* ctx = static_cast<TaggedRequestCtx*>(user_data);
      ++ctx->log->request_calls;
      ctx->log->last_request_tag = ctx->tag;
      return true;
    };

    // Registration order is independent (request first, then session).
    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                   +request_hook, &req_ctx_1));
    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                   +session_hook, &log));

    // Overwriting before first session creation is allowed.
    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                   +request_hook, &req_ctx_2));

    // Resetting session slot independently leaves request slot intact.
    ASSERT_EQ(kTurboWinHttpOk,
              FlutterTurboFetchWinHttpSetSessionConfigurator(nullptr, nullptr));

    TurboSessionManager manager;
    auto conn = manager.AcquireConnection(L"example.com", 443);
    ASSERT_NE(nullptr, conn);
    HINTERNET raw_req = WinHttpOpenRequest(
        conn->handle, L"GET", L"/", nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    ASSERT_NE(nullptr, raw_req);
    ScopedWinHttpHandle req_guard(raw_req);

    ValidatedWinHttpRequest validated;
    std::string err_msg;
    ASSERT_TRUE(ValidateWinHttpRequest(
        MakeTestRequest("req-subcase-a", "https://example.com/", "GET"),
        &validated, &err_msg));
    auto outcome =
        WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"GET");
    ASSERT_TRUE(outcome.ok);
    ASSERT_EQ(0, log.session_calls);
    ASSERT_EQ(1, log.request_calls);
    ASSERT_EQ(20, log.last_request_tag);
    manager.Shutdown();
  }

  // Subcase B: Overwrite session slot, reset request slot to nullptr ->
  // request hook is cleared while overwritten session hook still runs.
  {
    ScopedConfiguratorReset guard;

    struct CallLog {
      int session_calls = 0;
      int last_session_tag = 0;
      int request_calls = 0;
    } log;

    struct TaggedSessionCtx {
      CallLog* log = nullptr;
      int tag = 0;
    };
    TaggedSessionCtx sess_ctx_1{&log, 1};
    TaggedSessionCtx sess_ctx_2{&log, 2};

    auto session_hook = [](TurboWinHttpHandle /*session_handle*/,
                           void* user_data) -> bool {
      auto* ctx = static_cast<TaggedSessionCtx*>(user_data);
      ++ctx->log->session_calls;
      ctx->log->last_session_tag = ctx->tag;
      return true;
    };
    auto request_hook = [](TurboWinHttpHandle /*request_handle*/,
                           const TurboWinHttpRequestInfo* /*info*/,
                           void* user_data) -> bool {
      ++static_cast<CallLog*>(user_data)->request_calls;
      return true;
    };

    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                   +session_hook, &sess_ctx_1));
    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                   +request_hook, &log));
    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                   +session_hook, &sess_ctx_2));

    // Resetting request slot independently leaves session slot intact.
    ASSERT_EQ(kTurboWinHttpOk,
              FlutterTurboFetchWinHttpSetRequestConfigurator(nullptr, nullptr));

    TurboSessionManager manager;
    auto conn = manager.AcquireConnection(L"example.com", 443);
    ASSERT_NE(nullptr, conn);
    HINTERNET raw_req = WinHttpOpenRequest(
        conn->handle, L"GET", L"/", nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    ASSERT_NE(nullptr, raw_req);
    ScopedWinHttpHandle req_guard(raw_req);

    ValidatedWinHttpRequest validated;
    std::string err_msg;
    ASSERT_TRUE(ValidateWinHttpRequest(
        MakeTestRequest("req-subcase-b", "https://example.com/", "GET"),
        &validated, &err_msg));
    auto outcome =
        WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"GET");
    ASSERT_TRUE(outcome.ok);
    ASSERT_EQ(1, log.session_calls);
    ASSERT_EQ(2, log.last_session_tag);
    ASSERT_EQ(0, log.request_calls);
    manager.Shutdown();
  }
}

TURBO_TEST(
    WinHttpConfigurator_NullConfiguratorWithNonNullUserData_ReturnsInvalidArgument) {
  ScopedConfiguratorReset guard;

  struct CallCounts {
    int session_calls = 0;
    int request_calls = 0;
  } counts;

  auto session_hook = [](TurboWinHttpHandle /*session_handle*/,
                         void* user_data) -> bool {
    ++static_cast<CallCounts*>(user_data)->session_calls;
    return true;
  };
  auto request_hook = [](TurboWinHttpHandle /*request_handle*/,
                         const TurboWinHttpRequestInfo* /*info*/,
                         void* user_data) -> bool {
    ++static_cast<CallCounts*>(user_data)->request_calls;
    return true;
  };

  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 +session_hook, &counts));
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                 +request_hook, &counts));

  // Before initialization: nullptr configurator with non-null user_data must fail
  // without clobbering either existing registration.
  ASSERT_EQ(kTurboWinHttpInvalidArgument,
            FlutterTurboFetchWinHttpSetSessionConfigurator(nullptr, &counts));
  ASSERT_EQ(kTurboWinHttpInvalidArgument,
            FlutterTurboFetchWinHttpSetRequestConfigurator(nullptr, &counts));

  // Verify both existing registrations remain active via real invocation.
  TurboSessionManager manager;
  auto conn = manager.AcquireConnection(L"example.com", 443);
  ASSERT_NE(nullptr, conn);
  HINTERNET raw_req = WinHttpOpenRequest(
      conn->handle, L"GET", L"/", nullptr, WINHTTP_NO_REFERER,
      WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
  ASSERT_NE(nullptr, raw_req);
  ScopedWinHttpHandle req_guard(raw_req);

  ValidatedWinHttpRequest validated;
  std::string err_msg;
  ASSERT_TRUE(ValidateWinHttpRequest(
      MakeTestRequest("req-invalid-arg", "https://example.com/", "GET"),
      &validated, &err_msg));
  ASSERT_TRUE(
      WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"GET").ok);
  ASSERT_EQ(1, counts.session_calls);
  ASSERT_EQ(1, counts.request_calls);

  // After initialization: invalid argument check still takes precedence.
  ASSERT_EQ(kTurboWinHttpInvalidArgument,
            FlutterTurboFetchWinHttpSetSessionConfigurator(nullptr, &counts));
  ASSERT_EQ(kTurboWinHttpInvalidArgument,
            FlutterTurboFetchWinHttpSetRequestConfigurator(nullptr, &counts));

  manager.Shutdown();
}

TURBO_TEST(
    WinHttpConfigurator_SetAfterFirstSessionInit_ReturnsAlreadyInitializedForBothApis) {
  ScopedConfiguratorReset guard;

  TurboSessionManager manager;
  HINTERNET session = manager.AcquireSession();
  ASSERT_NE(nullptr, session);
  ASSERT_TRUE(WinHttpConfiguratorRegistry::IsInitialized());

  // Both APIs must reject further registration and resets after first init.
  ASSERT_EQ(kTurboWinHttpAlreadyInitialized,
            FlutterTurboFetchWinHttpSetSessionConfigurator(
                &NoOpSessionConfigurator, nullptr));
  ASSERT_EQ(kTurboWinHttpAlreadyInitialized,
            FlutterTurboFetchWinHttpSetRequestConfigurator(
                &NoOpRequestConfigurator, nullptr));
  ASSERT_EQ(kTurboWinHttpAlreadyInitialized,
            FlutterTurboFetchWinHttpSetSessionConfigurator(nullptr, nullptr));
  ASSERT_EQ(kTurboWinHttpAlreadyInitialized,
            FlutterTurboFetchWinHttpSetRequestConfigurator(nullptr, nullptr));

  // Lock persists across Shutdown() (process-lifetime lock).
  manager.Shutdown();
  ASSERT_TRUE(manager.IsShutdown());
  ASSERT_TRUE(WinHttpConfiguratorRegistry::IsInitialized());
  ASSERT_EQ(kTurboWinHttpAlreadyInitialized,
            FlutterTurboFetchWinHttpSetSessionConfigurator(
                &NoOpSessionConfigurator, nullptr));
  ASSERT_EQ(kTurboWinHttpAlreadyInitialized,
            FlutterTurboFetchWinHttpSetRequestConfigurator(
                &NoOpRequestConfigurator, nullptr));
}

TURBO_TEST(
    WinHttpConfigurator_SessionConfigurator_AppliesOptionsAndReappliesAfterShutdown) {
  ScopedConfiguratorReset guard;

  struct SessionHookState {
    std::atomic<int> call_count{0};
    DWORD connect_timeout_ms = 12345;
    DWORD max_conns_per_server = 12;
  } state;

  auto session_hook = [](TurboWinHttpHandle session_handle,
                         void* user_data) -> bool {
    auto* s = static_cast<SessionHookState*>(user_data);
    s->call_count.fetch_add(1);
    if (!WinHttpSetOption(session_handle, WINHTTP_OPTION_CONNECT_TIMEOUT,
                          &s->connect_timeout_ms,
                          sizeof(s->connect_timeout_ms))) {
      return false;
    }
    if (!WinHttpSetOption(session_handle, WINHTTP_OPTION_MAX_CONNS_PER_SERVER,
                          &s->max_conns_per_server,
                          sizeof(s->max_conns_per_server))) {
      return false;
    }
    return true;
  };

  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 +session_hook, &state));

  TurboSessionManager manager;
  HINTERNET session1 = manager.AcquireSession();
  ASSERT_NE(nullptr, session1);
  ASSERT_EQ(1, state.call_count.load());

  DWORD queried_timeout = 0;
  ASSERT_TRUE(
      QueryDwordOption(session1, WINHTTP_OPTION_CONNECT_TIMEOUT, &queried_timeout));
  ASSERT_EQ(static_cast<DWORD>(12345), queried_timeout);

  DWORD queried_max_conns = 0;
  ASSERT_TRUE(QueryDwordOption(session1, WINHTTP_OPTION_MAX_CONNS_PER_SERVER,
                               &queried_max_conns));
  ASSERT_EQ(static_cast<DWORD>(12), queried_max_conns);

  // Acquiring again while active must reuse the session without re-invoking hook.
  ASSERT_EQ(session1, manager.AcquireSession());
  ASSERT_EQ(1, state.call_count.load());

  // After Shutdown(), recreating the session must re-apply the registered hook.
  manager.Shutdown();
  HINTERNET session2 = manager.AcquireSession();
  ASSERT_NE(nullptr, session2);
  ASSERT_EQ(2, state.call_count.load());

  queried_timeout = 0;
  ASSERT_TRUE(
      QueryDwordOption(session2, WINHTTP_OPTION_CONNECT_TIMEOUT, &queried_timeout));
  ASSERT_EQ(static_cast<DWORD>(12345), queried_timeout);

  // A separate TurboSessionManager instance (e.g., multi-window / re-attached
  // plugin) must also receive the registered session configurator.
  TurboSessionManager second_manager;
  HINTERNET second_session = second_manager.AcquireSession();
  ASSERT_NE(nullptr, second_session);
  ASSERT_EQ(3, state.call_count.load());

  queried_timeout = 0;
  ASSERT_TRUE(QueryDwordOption(second_session, WINHTTP_OPTION_CONNECT_TIMEOUT,
                               &queried_timeout));
  ASSERT_EQ(static_cast<DWORD>(12345), queried_timeout);

  second_manager.Shutdown();
  manager.Shutdown();
}

TURBO_TEST(
    WinHttpConfigurator_SessionConfigurator_FailureAndException_KeepUninitializedAndAllowRecovery) {
  ScopedConfiguratorReset guard;

  // 1. Returning false keeps state uninitialized and fails executor with "unknown".
  auto failing_hook = [](TurboWinHttpHandle /*session_handle*/,
                         void* /*user_data*/) -> bool { return false; };
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 +failing_hook, nullptr));

  {
    TurboSessionManager manager;
    std::string cfg_error;
    ASSERT_EQ(nullptr, manager.AcquireSession(&cfg_error));
    ASSERT_TRUE(manager.IsShutdown());
    ASSERT_FALSE(cfg_error.empty());
    ASSERT_FALSE(WinHttpConfiguratorRegistry::IsInitialized());
  }

  {
    TurboHttpExecutor executor;
    TurboHttpResponse response =
        ExecuteSyncForConfiguratorTest(executor, MakeTestRequest("req-sess-false"));
    ASSERT_NE(nullptr, response.error_code());
    ASSERT_EQ(std::string("unknown"), *response.error_code());
    ASSERT_FALSE(WinHttpConfiguratorRegistry::IsInitialized());
  }

  // 2. Throwing a C++ exception is defensively caught and keeps state uninitialized.
  auto throwing_hook = [](TurboWinHttpHandle /*session_handle*/,
                          void* /*user_data*/) -> bool {
    throw std::runtime_error("boom in session configurator");
  };
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 +throwing_hook, nullptr));

  {
    TurboHttpExecutor executor;
    TurboHttpResponse response =
        ExecuteSyncForConfiguratorTest(executor, MakeTestRequest("req-sess-throw"));
    ASSERT_NE(nullptr, response.error_code());
    ASSERT_EQ(std::string("unknown"), *response.error_code());
    ASSERT_FALSE(WinHttpConfiguratorRegistry::IsInitialized());
  }

  // 3. Re-registering a working configurator recovers cleanly and locks on success.
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 &NoOpSessionConfigurator, nullptr));
  TurboSessionManager recovered_manager;
  ASSERT_NE(nullptr, recovered_manager.AcquireSession());
  ASSERT_TRUE(WinHttpConfiguratorRegistry::IsInitialized());
  recovered_manager.Shutdown();
}

TURBO_TEST(
    WinHttpConfigurator_SessionConfigurator_ReentrantRegistration_ReturnsAlreadyInitializedWithoutDeadlock) {
  ScopedConfiguratorReset guard;

  struct ReentrantState {
    TurboWinHttpStatus session_reenter_status = kTurboWinHttpOk;
    TurboWinHttpStatus request_reenter_status = kTurboWinHttpOk;
  } state;

  auto reentrant_hook = [](TurboWinHttpHandle /*session_handle*/,
                           void* user_data) -> bool {
    auto* s = static_cast<ReentrantState*>(user_data);
    s->session_reenter_status = FlutterTurboFetchWinHttpSetSessionConfigurator(
        &NoOpSessionConfigurator, nullptr);
    s->request_reenter_status = FlutterTurboFetchWinHttpSetRequestConfigurator(
        &NoOpRequestConfigurator, nullptr);
    return true;
  };

  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 +reentrant_hook, &state));

  TurboSessionManager manager;
  ASSERT_NE(nullptr, manager.AcquireSession());
  ASSERT_EQ(kTurboWinHttpAlreadyInitialized, state.session_reenter_status);
  ASSERT_EQ(kTurboWinHttpAlreadyInitialized, state.request_reenter_status);

  manager.Shutdown();
}

TURBO_TEST(
    WinHttpConfigurator_RequestConfigurator_ReceivesZeroCopyRequestInfoAndAppliesOptions) {
  ScopedConfiguratorReset guard;

  struct CapturedInfo {
    int call_count = 0;
    size_t struct_size = 0;
    std::wstring host;
    uint16_t port = 0;
    bool is_https = false;
    std::wstring method;
    std::wstring path_and_query;
  } captured;

  auto req_hook = [](TurboWinHttpHandle request_handle,
                     const TurboWinHttpRequestInfo* info,
                     void* user_data) -> bool {
    auto* c = static_cast<CapturedInfo*>(user_data);
    ++c->call_count;
    if (info == nullptr) {
      return false;
    }
    c->struct_size = info->struct_size;
    c->host = info->host != nullptr ? info->host : L"";
    c->port = info->port;
    c->is_https = info->is_https;
    c->method = info->method != nullptr ? info->method : L"";
    c->path_and_query =
        info->path_and_query != nullptr ? info->path_and_query : L"";

    if (info->is_https) {
      DWORD sec_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA;
      return WinHttpSetOption(request_handle, WINHTTP_OPTION_SECURITY_FLAGS,
                              &sec_flags, sizeof(sec_flags)) != FALSE;
    }
    return true;
  };

  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                 +req_hook, &captured));

  TurboSessionManager manager;
  auto conn = manager.AcquireConnection(L"example.com", 8443);
  ASSERT_NE(nullptr, conn);

  // Case 1: HTTPS standard method with explicit port and query string.
  {
    HINTERNET raw_req =
        WinHttpOpenRequest(conn->handle, L"POST", L"/v1/items?a=1", nullptr,
                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                           WINHTTP_FLAG_SECURE);
    ASSERT_NE(nullptr, raw_req);
    ScopedWinHttpHandle req_guard(raw_req);

    ValidatedWinHttpRequest validated;
    std::string err_msg;
    ASSERT_TRUE(ValidateWinHttpRequest(
        MakeTestRequest("req-info", "https://example.com:8443/v1/items?a=1",
                        "POST", /*follow_redirects=*/true,
                        /*allow_bad_certificates=*/false),
        &validated, &err_msg));

    auto outcome =
        WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"POST");
    ASSERT_TRUE(outcome.ok);
    ASSERT_EQ(1, captured.call_count);
    ASSERT_EQ(sizeof(TurboWinHttpRequestInfo), captured.struct_size);
    ASSERT_TRUE(captured.host == L"example.com");
    ASSERT_EQ(static_cast<uint16_t>(8443), captured.port);
    ASSERT_TRUE(captured.is_https);
    ASSERT_TRUE(captured.method == L"POST");
    ASSERT_TRUE(captured.path_and_query == L"/v1/items?a=1");

    // With allow_bad_certificates == false, hook's security flags must be preserved.
    DWORD queried_sec_flags = 0;
    ASSERT_TRUE(QueryDwordOption(raw_req, WINHTTP_OPTION_SECURITY_FLAGS,
                                 &queried_sec_flags));
    ASSERT_TRUE((queried_sec_flags & SECURITY_FLAG_IGNORE_UNKNOWN_CA) != 0);
  }

  // Case 2: Plain HTTP with default port 80, custom HTTP method (heap-allocated
  // wide string), and allow_bad_certificates == true (must safely ignore TLS
  // security flags on non-HTTPS handles).
  {
    auto http_conn = manager.AcquireConnection(L"plain.example.com", 80);
    ASSERT_NE(nullptr, http_conn);
    HINTERNET raw_req = WinHttpOpenRequest(
        http_conn->handle, L"M-SEARCH", L"/discover", nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    ASSERT_NE(nullptr, raw_req);
    ScopedWinHttpHandle req_guard(raw_req);

    ValidatedWinHttpRequest validated;
    std::string err_msg;
    ASSERT_TRUE(ValidateWinHttpRequest(
        MakeTestRequest("req-http-custom", "http://plain.example.com/discover",
                        "M-SEARCH", /*follow_redirects=*/true,
                        /*allow_bad_certificates=*/true),
        &validated, &err_msg));

    auto outcome =
        WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"M-SEARCH");
    ASSERT_TRUE(outcome.ok);
    ASSERT_EQ(2, captured.call_count);
    ASSERT_EQ(sizeof(TurboWinHttpRequestInfo), captured.struct_size);
    ASSERT_TRUE(captured.host == L"plain.example.com");
    ASSERT_EQ(static_cast<uint16_t>(80), captured.port);
    ASSERT_FALSE(captured.is_https);
    ASSERT_TRUE(captured.method == L"M-SEARCH");
    ASSERT_TRUE(captured.path_and_query == L"/discover");
  }

  // Case 3: IPv6 literal keeps brackets in host, lowercase method is ASCII
  // uppercased, and #fragment is stripped with empty path defaulting to "/".
  {
    auto ipv6_conn = manager.AcquireConnection(L"[::1]", 8443);
    ASSERT_NE(nullptr, ipv6_conn);
    HINTERNET raw_req = WinHttpOpenRequest(
        ipv6_conn->handle, L"PATCH", L"/", nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    ASSERT_NE(nullptr, raw_req);
    ScopedWinHttpHandle req_guard(raw_req);

    ValidatedWinHttpRequest validated;
    std::string err_msg;
    ASSERT_TRUE(ValidateWinHttpRequest(
        MakeTestRequest("req-ipv6-info", "https://[::1]:8443#sec", "patch",
                        /*follow_redirects=*/true,
                        /*allow_bad_certificates=*/false),
        &validated, &err_msg));

    auto outcome =
        WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"PATCH");
    ASSERT_TRUE(outcome.ok);
    ASSERT_EQ(3, captured.call_count);
    ASSERT_TRUE(captured.host == L"[::1]");
    ASSERT_EQ(static_cast<uint16_t>(8443), captured.port);
    ASSERT_TRUE(captured.is_https);
    ASSERT_TRUE(captured.method == L"PATCH");
    ASSERT_TRUE(captured.path_and_query == L"/");
  }

  manager.Shutdown();
}

TURBO_TEST(
    WinHttpConfigurator_PrepareRequestHandle_RespectsSessionTimeoutsAndEnforcesPluginConstraints) {
  // Case 0: Without any configurator, session applies backward-compatible
  // default timeouts (60s resolve/connect, 30s send/receive).
  {
    ScopedConfiguratorReset guard;
    TurboSessionManager default_manager;
    HINTERNET default_session = default_manager.AcquireSession();
    ASSERT_NE(nullptr, default_session);

    DWORD resolve_ms = 0;
    DWORD connect_ms = 0;
    DWORD send_ms = 0;
    DWORD receive_ms = 0;
    ASSERT_TRUE(QueryDwordOption(default_session,
                                 WINHTTP_OPTION_RESOLVE_TIMEOUT, &resolve_ms));
    ASSERT_TRUE(QueryDwordOption(default_session,
                                 WINHTTP_OPTION_CONNECT_TIMEOUT, &connect_ms));
    ASSERT_TRUE(QueryDwordOption(default_session, WINHTTP_OPTION_SEND_TIMEOUT,
                                 &send_ms));
    ASSERT_TRUE(QueryDwordOption(default_session,
                                 WINHTTP_OPTION_RECEIVE_TIMEOUT, &receive_ms));
    ASSERT_EQ(static_cast<DWORD>(60000), resolve_ms);
    ASSERT_EQ(static_cast<DWORD>(60000), connect_ms);
    ASSERT_EQ(static_cast<DWORD>(30000), send_ms);
    ASSERT_EQ(static_cast<DWORD>(30000), receive_ms);
    default_manager.Shutdown();
  }

  ScopedConfiguratorReset guard;

  // Configure session-level default timeouts.
  auto session_hook = [](TurboWinHttpHandle session_handle,
                         void* /*user_data*/) -> bool {
    DWORD connect_ms = 11111;
    DWORD send_ms = 22222;
    DWORD receive_ms = 33333;
    return WinHttpSetOption(session_handle, WINHTTP_OPTION_CONNECT_TIMEOUT,
                            &connect_ms, sizeof(connect_ms)) &&
           WinHttpSetOption(session_handle, WINHTTP_OPTION_SEND_TIMEOUT,
                            &send_ms, sizeof(send_ms)) &&
           WinHttpSetOption(session_handle, WINHTTP_OPTION_RECEIVE_TIMEOUT,
                            &receive_ms, sizeof(receive_ms));
  };

  // Request hook sets a narrow security flag and a custom connect timeout;
  // plugin constraints (explicit Dio timeouts and deprecated
  // allow_bad_certificates == true) must take precedence afterward.
  auto req_hook = [](TurboWinHttpHandle request_handle,
                     const TurboWinHttpRequestInfo* /*info*/,
                     void* /*user_data*/) -> bool {
    DWORD sec_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA;
    DWORD req_connect_ms = 9999;
    return WinHttpSetOption(request_handle, WINHTTP_OPTION_SECURITY_FLAGS,
                            &sec_flags, sizeof(sec_flags)) != FALSE &&
           WinHttpSetOption(request_handle, WINHTTP_OPTION_CONNECT_TIMEOUT,
                            &req_connect_ms, sizeof(req_connect_ms)) != FALSE;
  };

  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 +session_hook, nullptr));
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                 +req_hook, nullptr));

  TurboSessionManager manager;
  auto conn = manager.AcquireConnection(L"example.com", 443);
  ASSERT_NE(nullptr, conn);

  // Case 1: No timeouts specified on Dio request -> inherit all session defaults.
  {
    HINTERNET raw_req = WinHttpOpenRequest(
        conn->handle, L"GET", L"/", nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    ASSERT_NE(nullptr, raw_req);
    ScopedWinHttpHandle req_guard(raw_req);

    ValidatedWinHttpRequest validated;
    std::string err_msg;
    ASSERT_TRUE(ValidateWinHttpRequest(
        MakeTestRequest("req-inherit", "https://example.com/", "GET",
                        /*follow_redirects=*/false,
                        /*allow_bad_certificates=*/true),
        &validated, &err_msg));

    auto outcome =
        WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"GET");
    ASSERT_TRUE(outcome.ok);

    DWORD connect_ms = 0;
    DWORD send_ms = 0;
    DWORD receive_ms = 0;
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_CONNECT_TIMEOUT, &connect_ms));
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_SEND_TIMEOUT, &send_ms));
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_RECEIVE_TIMEOUT, &receive_ms));
    ASSERT_EQ(static_cast<DWORD>(9999), connect_ms);
    ASSERT_EQ(static_cast<DWORD>(22222), send_ms);
    ASSERT_EQ(static_cast<DWORD>(33333), receive_ms);

    // Deprecated allow_bad_certificates == true must override after hook.
    DWORD sec_flags = 0;
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_SECURITY_FLAGS, &sec_flags));
    const DWORD expected_bad_cert_flags =
        SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
        SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
        SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
    ASSERT_EQ(expected_bad_cert_flags, sec_flags & expected_bad_cert_flags);
  }

  // Case 2: Only connect_timeout_ms specified -> override resolve/connect only.
  {
    HINTERNET raw_req = WinHttpOpenRequest(
        conn->handle, L"GET", L"/", nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    ASSERT_NE(nullptr, raw_req);
    ScopedWinHttpHandle req_guard(raw_req);

    ValidatedWinHttpRequest validated;
    std::string err_msg;
    ASSERT_TRUE(ValidateWinHttpRequest(
        MakeTestRequest("req-partial-timeout", "https://example.com/", "GET",
                        /*follow_redirects=*/true,
                        /*allow_bad_certificates=*/false,
                        /*connect_timeout_ms=*/4567,
                        /*send_timeout_ms=*/std::nullopt,
                        /*receive_timeout_ms=*/std::nullopt),
        &validated, &err_msg));

    auto outcome =
        WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"GET");
    ASSERT_TRUE(outcome.ok);

    DWORD resolve_ms = 0;
    DWORD connect_ms = 0;
    DWORD send_ms = 0;
    DWORD receive_ms = 0;
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_RESOLVE_TIMEOUT, &resolve_ms));
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_CONNECT_TIMEOUT, &connect_ms));
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_SEND_TIMEOUT, &send_ms));
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_RECEIVE_TIMEOUT, &receive_ms));
    ASSERT_EQ(static_cast<DWORD>(4567), resolve_ms);
    ASSERT_EQ(static_cast<DWORD>(4567), connect_ms);
    ASSERT_EQ(static_cast<DWORD>(22222), send_ms);
    ASSERT_EQ(static_cast<DWORD>(33333), receive_ms);
  }

  // Case 3: Only send_timeout_ms & receive_timeout_ms specified -> override
  // those phases while leaving connect timeout untouched.
  {
    HINTERNET raw_req = WinHttpOpenRequest(
        conn->handle, L"GET", L"/", nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    ASSERT_NE(nullptr, raw_req);
    ScopedWinHttpHandle req_guard(raw_req);

    ValidatedWinHttpRequest validated;
    std::string err_msg;
    ASSERT_TRUE(ValidateWinHttpRequest(
        MakeTestRequest("req-send-recv-timeout", "https://example.com/", "GET",
                        /*follow_redirects=*/true,
                        /*allow_bad_certificates=*/false,
                        /*connect_timeout_ms=*/std::nullopt,
                        /*send_timeout_ms=*/5555,
                        /*receive_timeout_ms=*/6666),
        &validated, &err_msg));

    auto outcome =
        WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"GET");
    ASSERT_TRUE(outcome.ok);

    DWORD connect_ms = 0;
    DWORD send_ms = 0;
    DWORD receive_ms = 0;
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_CONNECT_TIMEOUT, &connect_ms));
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_SEND_TIMEOUT, &send_ms));
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_RECEIVE_TIMEOUT, &receive_ms));
    ASSERT_EQ(static_cast<DWORD>(9999), connect_ms);
    ASSERT_EQ(static_cast<DWORD>(5555), send_ms);
    ASSERT_EQ(static_cast<DWORD>(6666), receive_ms);
  }

  // Case 4: Clamping boundaries (negative/zero -> 0, > INT_MAX -> INT_MAX).
  {
    HINTERNET raw_req = WinHttpOpenRequest(
        conn->handle, L"GET", L"/", nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    ASSERT_NE(nullptr, raw_req);
    ScopedWinHttpHandle req_guard(raw_req);

    ValidatedWinHttpRequest validated;
    std::string err_msg;
    ASSERT_TRUE(ValidateWinHttpRequest(
        MakeTestRequest("req-clamp-timeout", "https://example.com/", "GET",
                        /*follow_redirects=*/true,
                        /*allow_bad_certificates=*/false,
                        /*connect_timeout_ms=*/-100,
                        /*send_timeout_ms=*/0,
                        /*receive_timeout_ms=*/static_cast<int64_t>(INT_MAX) +
                            5000),
        &validated, &err_msg));

    auto outcome =
        WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"GET");
    ASSERT_TRUE(outcome.ok);

    DWORD resolve_ms = 99;
    DWORD connect_ms = 99;
    DWORD send_ms = 99;
    DWORD receive_ms = 0;
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_RESOLVE_TIMEOUT, &resolve_ms));
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_CONNECT_TIMEOUT, &connect_ms));
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_SEND_TIMEOUT, &send_ms));
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_RECEIVE_TIMEOUT, &receive_ms));
    ASSERT_EQ(static_cast<DWORD>(0), resolve_ms);
    ASSERT_EQ(static_cast<DWORD>(0), connect_ms);
    ASSERT_EQ(static_cast<DWORD>(0), send_ms);
    ASSERT_EQ(static_cast<DWORD>(INT_MAX), receive_ms);
  }

  manager.Shutdown();
}

TURBO_TEST(
    WinHttpConfigurator_RequestConfigurator_FailureAndException_AbortBeforeSendWithUnknownError) {
  // 1. Returning false aborts before network send and returns "unknown".
  {
    ScopedConfiguratorReset guard;
    auto failing_req_hook = [](TurboWinHttpHandle /*request_handle*/,
                               const TurboWinHttpRequestInfo* /*info*/,
                               void* /*user_data*/) -> bool { return false; };
    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                   +failing_req_hook, nullptr));

    TurboHttpExecutor executor;
    TurboHttpResponse response = ExecuteSyncForConfiguratorTest(
        executor, MakeTestRequest("req-hook-false"));
    ASSERT_NE(nullptr, response.error_code());
    ASSERT_EQ(std::string("unknown"), *response.error_code());
    ASSERT_NE(nullptr, response.error_message());
    ASSERT_TRUE(WinHttpConfiguratorRegistry::IsInitialized());
  }

  // 2. Throwing a C++ exception is caught defensively and returns "unknown".
  {
    ScopedConfiguratorReset guard;
    auto throwing_req_hook = [](TurboWinHttpHandle /*request_handle*/,
                                const TurboWinHttpRequestInfo* /*info*/,
                                void* /*user_data*/) -> bool {
      throw std::runtime_error("boom in request configurator");
    };
    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                   +throwing_req_hook, nullptr));

    TurboHttpExecutor executor;
    TurboHttpResponse response = ExecuteSyncForConfiguratorTest(
        executor, MakeTestRequest("req-hook-throw"));
    ASSERT_NE(nullptr, response.error_code());
    ASSERT_EQ(std::string("unknown"), *response.error_code());
    ASSERT_NE(nullptr, response.error_message());
    ASSERT_TRUE(WinHttpConfiguratorRegistry::IsInitialized());
  }
}

TURBO_TEST(
    WinHttpConfigurator_PreCancelledRequestContext_SkipsSessionAndRequestConfiguratorsWithoutLocking) {
  ScopedConfiguratorReset guard;

  std::atomic<int> session_hook_calls{0};
  auto session_hook = [](TurboWinHttpHandle /*session_handle*/,
                         void* user_data) -> bool {
    static_cast<std::atomic<int>*>(user_data)->fetch_add(1);
    return true;
  };
  std::atomic<int> req_hook_calls{0};
  auto req_hook = [](TurboWinHttpHandle /*request_handle*/,
                     const TurboWinHttpRequestInfo* /*info*/,
                     void* user_data) -> bool {
    static_cast<std::atomic<int>*>(user_data)->fetch_add(1);
    return true;
  };
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 +session_hook, &session_hook_calls));
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                 +req_hook, &req_hook_calls));

  ValidatedWinHttpRequest validated;
  std::string err_msg;
  ASSERT_TRUE(ValidateWinHttpRequest(
      MakeTestRequest("req-precancel", "https://example.com/", "GET"),
      &validated, &err_msg));

  RequestContext ctx;
  ctx.is_cancelled = true;

  WinHttpTransport transport;
  TurboHttpResponse response = transport.Execute(validated, ctx);
  ASSERT_NE(nullptr, response.error_code());
  ASSERT_EQ(std::string("cancel"), *response.error_code());
  ASSERT_EQ(0, session_hook_calls.load());
  ASSERT_EQ(0, req_hook_calls.load());
  ASSERT_FALSE(WinHttpConfiguratorRegistry::IsInitialized());
  transport.Shutdown();
}

TURBO_TEST(
    WinHttpConfigurator_PrepareRequestHandle_AppliesDefaultAutologonHighBeforeHookAndPreservesReceiveResponseTimeout) {
  ScopedConfiguratorReset guard;

  struct HookObservation {
    DWORD observed_autologon_before = 999;
    bool query_ok = false;
    bool override_to_medium = false;
    bool set_custom_receive_response_timeout = false;
  } obs;

  auto req_hook = [](TurboWinHttpHandle request_handle,
                     const TurboWinHttpRequestInfo* /*info*/,
                     void* user_data) -> bool {
    auto* o = static_cast<HookObservation*>(user_data);
    DWORD size = sizeof(DWORD);
    o->query_ok = WinHttpQueryOption(request_handle,
                                     WINHTTP_OPTION_AUTOLOGON_POLICY,
                                     &o->observed_autologon_before,
                                     &size) != FALSE;
    if (o->override_to_medium) {
      DWORD medium = WINHTTP_AUTOLOGON_SECURITY_LEVEL_MEDIUM;
      if (!WinHttpSetOption(request_handle, WINHTTP_OPTION_AUTOLOGON_POLICY,
                            &medium, sizeof(medium))) {
        return false;
      }
    }
    if (o->set_custom_receive_response_timeout) {
      // Must be >= session default RECEIVE_TIMEOUT (30000ms) or WinHTTP clamps
      // RECEIVE_RESPONSE_TIMEOUT up to RECEIVE_TIMEOUT.
      DWORD resp_timeout = 45000;
      if (!WinHttpSetOption(request_handle,
                            WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT,
                            &resp_timeout, sizeof(resp_timeout))) {
        return false;
      }
    }
    return true;
  };

  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                 +req_hook, &obs));

  TurboSessionManager manager;
  auto conn = manager.AcquireConnection(L"example.com", 443);
  ASSERT_NE(nullptr, conn);

  // Case 1: Default autologon policy is HIGH before RequestConfigurator runs,
  // and explicit receive_timeout_ms does NOT clobber
  // WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT set by the hook (SP-S3 Plan A).
  {
    obs.override_to_medium = false;
    obs.set_custom_receive_response_timeout = true;
    HINTERNET raw_req = WinHttpOpenRequest(
        conn->handle, L"GET", L"/", nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    ASSERT_NE(nullptr, raw_req);
    ScopedWinHttpHandle req_guard(raw_req);

    ValidatedWinHttpRequest validated;
    std::string err_msg;
    ASSERT_TRUE(ValidateWinHttpRequest(
        MakeTestRequest("req-autologon-default", "https://example.com/", "GET",
                        /*follow_redirects=*/true,
                        /*allow_bad_certificates=*/false,
                        /*connect_timeout_ms=*/std::nullopt,
                        /*send_timeout_ms=*/std::nullopt,
                        /*receive_timeout_ms=*/5555),
        &validated, &err_msg));
    auto outcome =
        WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"GET");
    ASSERT_TRUE(outcome.ok);
    ASSERT_TRUE(obs.query_ok);
    ASSERT_EQ(static_cast<DWORD>(WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH),
              obs.observed_autologon_before);

    DWORD receive_ms = 0;
    DWORD receive_resp_ms = 0;
    ASSERT_TRUE(
        QueryDwordOption(raw_req, WINHTTP_OPTION_RECEIVE_TIMEOUT, &receive_ms));
    ASSERT_TRUE(QueryDwordOption(
        raw_req, WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &receive_resp_ms));
    ASSERT_EQ(static_cast<DWORD>(5555), receive_ms);
    ASSERT_EQ(static_cast<DWORD>(45000), receive_resp_ms);
  }

  // Case 2: RequestConfigurator can override autologon policy back to MEDIUM.
  {
    obs.override_to_medium = true;
    obs.set_custom_receive_response_timeout = false;
    HINTERNET raw_req = WinHttpOpenRequest(
        conn->handle, L"GET", L"/", nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    ASSERT_NE(nullptr, raw_req);
    ScopedWinHttpHandle req_guard(raw_req);

    ValidatedWinHttpRequest validated;
    std::string err_msg;
    ASSERT_TRUE(ValidateWinHttpRequest(
        MakeTestRequest("req-autologon-override", "https://example.com/",
                        "GET"),
        &validated, &err_msg));
    auto outcome =
        WinHttpTransport::PrepareRequestHandle(raw_req, validated, L"GET");
    ASSERT_TRUE(outcome.ok);

    DWORD final_policy = 999;
    ASSERT_TRUE(QueryDwordOption(raw_req, WINHTTP_OPTION_AUTOLOGON_POLICY,
                                 &final_policy));
    ASSERT_EQ(static_cast<DWORD>(WINHTTP_AUTOLOGON_SECURITY_LEVEL_MEDIUM),
              final_policy);
  }

  manager.Shutdown();
}

TURBO_TEST(
    WinHttpConfigurator_SessionConfigurator_SingleFlightSharesFailureAndReentryDoesNotDeadlock) {
  // Subcase 1: Concurrent AcquireSession calls serialize via single-flight;
  // hook runs once, failure is shared to all waiters, and registry stays
  // unlocked for retry.
  {
    ScopedConfiguratorReset guard;

    struct SingleFlightState {
      std::mutex mtx;
      std::condition_variable cv;
      int hook_calls = 0;
      bool entered = false;
      bool t2_entering = false;
      bool release = false;
    } state;

    auto slow_failing_hook = [](TurboWinHttpHandle /*session_handle*/,
                                void* user_data) -> bool {
      auto* s = static_cast<SingleFlightState*>(user_data);
      {
        std::lock_guard<std::mutex> lock(s->mtx);
        ++s->hook_calls;
        s->entered = true;
      }
      s->cv.notify_all();

      std::unique_lock<std::mutex> lock(s->mtx);
      s->cv.wait_for(lock, std::chrono::seconds(5), [&] { return s->release; });
      return false;
    };

    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                   +slow_failing_hook, &state));

    TurboSessionManager manager;
    HINTERNET res1 = nullptr;
    HINTERNET res2 = nullptr;
    std::string err1;
    std::string err2;

    std::thread t1([&]() { res1 = manager.AcquireSession(&err1); });
    {
      std::unique_lock<std::mutex> lock(state.mtx);
      ASSERT_TRUE(state.cv.wait_for(lock, std::chrono::seconds(5),
                                    [&] { return state.entered; }));
    }

    std::thread t2([&]() {
      {
        std::lock_guard<std::mutex> lock(state.mtx);
        state.t2_entering = true;
      }
      state.cv.notify_all();
      res2 = manager.AcquireSession(&err2);
    });
    {
      std::unique_lock<std::mutex> lock(state.mtx);
      ASSERT_TRUE(state.cv.wait_for(lock, std::chrono::seconds(5),
                                    [&] { return state.t2_entering; }));
    }
    // Wait deterministically until t2 parks on init_cv_ before releasing t1.
    const auto park_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (manager.InitWaiterCount() < 1 &&
           std::chrono::steady_clock::now() < park_deadline) {
      std::this_thread::yield();
    }
    ASSERT_EQ(static_cast<size_t>(1), manager.InitWaiterCount());

    {
      std::lock_guard<std::mutex> lock(state.mtx);
      state.release = true;
    }
    state.cv.notify_all();

    t1.join();
    t2.join();

    ASSERT_EQ(1, state.hook_calls);
    ASSERT_EQ(nullptr, res1);
    ASSERT_EQ(nullptr, res2);
    ASSERT_FALSE(err1.empty());
    ASSERT_FALSE(err2.empty());
    ASSERT_FALSE(WinHttpConfiguratorRegistry::IsInitialized());
  }

  // Subcase 2: Reentrant AcquireSession from inside SessionConfigurator must
  // not deadlock and must fail with a non-empty configurator error.
  {
    ScopedConfiguratorReset guard;

    struct ReentryState {
      std::shared_ptr<TurboSessionManager> manager;
      std::mutex mtx;
      std::condition_variable cv;
      bool done = false;
      HINTERNET reentrant_result = reinterpret_cast<HINTERNET>(1);
      std::string reentrant_error;
    };
    auto state = std::make_shared<ReentryState>();
    state->manager = std::make_shared<TurboSessionManager>();

    auto reentrant_acquire_hook = [](TurboWinHttpHandle /*session_handle*/,
                                     void* user_data) -> bool {
      auto* s = static_cast<ReentryState*>(user_data);
      s->reentrant_result = s->manager->AcquireSession(&s->reentrant_error);
      return true;
    };

    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                   +reentrant_acquire_hook, state.get()));

    std::thread worker([state]() {
      std::string err;
      HINTERNET session = state->manager->AcquireSession(&err);
      (void)session;
      {
        std::lock_guard<std::mutex> lock(state->mtx);
        state->done = true;
      }
      state->cv.notify_all();
    });

    bool finished = false;
    {
      std::unique_lock<std::mutex> lock(state->mtx);
      finished = state->cv.wait_for(lock, std::chrono::seconds(2),
                                    [&] { return state->done; });
    }
    if (!finished) {
      // Detach so a deadlock failure reports cleanly instead of hanging in join.
      worker.detach();
      ASSERT_TRUE(finished);
    }
    worker.join();
    ASSERT_EQ(nullptr, state->reentrant_result);
    ASSERT_FALSE(state->reentrant_error.empty());
    state->manager->Shutdown();
  }

  // Subcase 3: Post-Shutdown recreation failure keeps process-lifetime lock.
  {
    ScopedConfiguratorReset guard;

    struct FlakyState {
      int calls = 0;
    } flaky;
    auto flaky_hook = [](TurboWinHttpHandle /*session_handle*/,
                         void* user_data) -> bool {
      auto* s = static_cast<FlakyState*>(user_data);
      return (++s->calls) == 1;
    };
    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                   +flaky_hook, &flaky));

    TurboSessionManager manager;
    ASSERT_NE(nullptr, manager.AcquireSession());
    ASSERT_TRUE(WinHttpConfiguratorRegistry::IsInitialized());

    manager.Shutdown();
    std::string err;
    ASSERT_EQ(nullptr, manager.AcquireSession(&err));
    ASSERT_FALSE(err.empty());
    ASSERT_TRUE(WinHttpConfiguratorRegistry::IsInitialized());
    ASSERT_EQ(kTurboWinHttpAlreadyInitialized,
              FlutterTurboFetchWinHttpSetSessionConfigurator(
                  &NoOpSessionConfigurator, nullptr));
  }
}

TURBO_TEST(
    WinHttpConfigurator_ReentrantExecutorShutdownFromHooks_DoesNotDeadlock) {
  // 1. Reentrant Shutdown() from SessionConfigurator.
  {
    ScopedConfiguratorReset guard;

    struct HookCtx {
      std::shared_ptr<TurboHttpExecutor> executor;
      std::mutex mtx;
      std::condition_variable cv;
      bool done = false;
    };
    auto ctx = std::make_shared<HookCtx>();
    ctx->executor = std::make_shared<TurboHttpExecutor>();

    auto hook = [](TurboWinHttpHandle /*session_handle*/,
                   void* user_data) -> bool {
      auto* c = static_cast<HookCtx*>(user_data);
      c->executor->Shutdown();
      return false;
    };
    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                   +hook, ctx.get()));

    ctx->executor->Execute(
        MakeTestRequest("req-reenter-sess-shutdown"),
        [ctx](TurboHttpResponse /*res*/) {
          {
            std::lock_guard<std::mutex> lock(ctx->mtx);
            ctx->done = true;
          }
          ctx->cv.notify_all();
        });

    std::unique_lock<std::mutex> lock(ctx->mtx);
    const bool finished = ctx->cv.wait_for(lock, std::chrono::seconds(2),
                                           [&] { return ctx->done; });
    ASSERT_TRUE(finished);
    lock.unlock();
    ctx->executor->Shutdown();
  }

  // 2. Reentrant Shutdown() from RequestConfigurator.
  {
    ScopedConfiguratorReset guard;

    struct HookCtx {
      std::shared_ptr<TurboHttpExecutor> executor;
      std::mutex mtx;
      std::condition_variable cv;
      bool done = false;
    };
    auto ctx = std::make_shared<HookCtx>();
    ctx->executor = std::make_shared<TurboHttpExecutor>();

    auto hook = [](TurboWinHttpHandle /*request_handle*/,
                   const TurboWinHttpRequestInfo* /*info*/,
                   void* user_data) -> bool {
      auto* c = static_cast<HookCtx*>(user_data);
      c->executor->Shutdown();
      return false;
    };
    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                   +hook, ctx.get()));

    ctx->executor->Execute(
        MakeTestRequest("req-reenter-req-shutdown"),
        [ctx](TurboHttpResponse /*res*/) {
          {
            std::lock_guard<std::mutex> lock(ctx->mtx);
            ctx->done = true;
          }
          ctx->cv.notify_all();
        });

    std::unique_lock<std::mutex> lock(ctx->mtx);
    const bool finished = ctx->cv.wait_for(lock, std::chrono::seconds(2),
                                           [&] { return ctx->done; });
    ASSERT_TRUE(finished);
    lock.unlock();
    ctx->executor->Shutdown();
  }
}

TURBO_TEST(
    WinHttpConfigurator_RequestConfigurator_CannotBreakInternalAsyncCallbackOrContext) {
  ScopedConfiguratorReset guard;

  LoopbackHttpServer server([](const RecordedHttpRequest& /*req*/) {
    return "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\n"
           "async";
  });

  struct TamperState {
    std::atomic<int> dummy_callback_calls{0};
  } tamper;

  auto req_hook = [](TurboWinHttpHandle request_handle,
                     const TurboWinHttpRequestInfo* /*info*/,
                     void* user_data) -> bool {
    auto* s = static_cast<TamperState*>(user_data);
    DWORD_PTR bogus_ctx = reinterpret_cast<DWORD_PTR>(s);
    if (!WinHttpSetOption(request_handle, WINHTTP_OPTION_CONTEXT_VALUE,
                          &bogus_ctx, sizeof(bogus_ctx))) {
      return false;
    }
    struct DummyHandler {
      static void CALLBACK OnStatus(HINTERNET /*h*/,
                                    DWORD_PTR context,
                                    DWORD /*status*/,
                                    LPVOID /*info*/,
                                    DWORD /*info_len*/) {
        if (context != 0) {
          reinterpret_cast<TamperState*>(context)
              ->dummy_callback_calls.fetch_add(1);
        }
      }
    };
    return WinHttpSetStatusCallback(
               request_handle, &DummyHandler::OnStatus,
               WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS |
                   WINHTTP_CALLBACK_FLAG_HANDLES,
               0) != WINHTTP_INVALID_STATUS_CALLBACK;
  };

  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                 +req_hook, &tamper));

  TurboHttpExecutor executor;
  TurboHttpResponse response = ExecuteSyncForConfiguratorTest(
      executor, MakeTestRequest("req-tamper-cb", server.Url("/check"), "GET"));

  ASSERT_EQ(nullptr, response.error_code());
  ASSERT_NE(nullptr, response.status_code());
  ASSERT_EQ(200, *response.status_code());
  ASSERT_NE(nullptr, response.body());
  const std::string body(response.body()->begin(), response.body()->end());
  ASSERT_EQ(std::string("async"), body);
  ASSERT_EQ(0, tamper.dummy_callback_calls.load());

  executor.Shutdown();
  server.Stop();
}

TURBO_TEST(
    WinHttpConfigurator_CancelDuringRequestConfigurator_ClosesDirectlyAndReturnsCancel) {
  ScopedConfiguratorReset guard;

  struct HookSyncState {
    std::mutex mtx;
    std::condition_variable cv;
    bool hook_entered = false;
    bool allow_return = false;
  } hook_sync;

  struct HookReleaseGuard {
    HookSyncState* s;
    ~HookReleaseGuard() {
      {
        std::lock_guard<std::mutex> lock(s->mtx);
        s->allow_return = true;
      }
      s->cv.notify_all();
    }
  } release_guard{&hook_sync};

  auto req_hook = [](TurboWinHttpHandle /*request_handle*/,
                     const TurboWinHttpRequestInfo* /*info*/,
                     void* user_data) -> bool {
    auto* s = static_cast<HookSyncState*>(user_data);
    {
      std::lock_guard<std::mutex> lock(s->mtx);
      s->hook_entered = true;
    }
    s->cv.notify_all();

    std::unique_lock<std::mutex> lock(s->mtx);
    s->cv.wait_for(lock, std::chrono::seconds(5),
                   [&] { return s->allow_return; });
    return true;
  };

  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                 +req_hook, &hook_sync));

  // Declare callback state BEFORE executor so ~TurboHttpExecutor() finishes
  // callbacks before captured state is destroyed on unwind.
  std::mutex res_mtx;
  std::condition_variable res_cv;
  std::optional<TurboHttpResponse> final_res;
  std::atomic<int> call_count{0};

  TurboHttpExecutor executor;
  executor.Execute(
      MakeTestRequest("req-cancel-in-hook", "https://example.com/", "GET"),
      [&](TurboHttpResponse res) {
        call_count.fetch_add(1);
        {
          std::lock_guard<std::mutex> lock(res_mtx);
          final_res = std::move(res);
        }
        res_cv.notify_all();
      });

  {
    std::unique_lock<std::mutex> lock(hook_sync.mtx);
    ASSERT_TRUE(hook_sync.cv.wait_for(lock, std::chrono::seconds(5),
                                      [&] { return hook_sync.hook_entered; }));
  }

  // Cancel arrives BEFORE WinHttpSetStatusCallback / handle registration; the
  // handle must be closed directly without hanging on HANDLE_CLOSING.
  executor.Cancel("req-cancel-in-hook");
  {
    std::lock_guard<std::mutex> lock(hook_sync.mtx);
    hook_sync.allow_return = true;
  }
  hook_sync.cv.notify_all();

  {
    std::unique_lock<std::mutex> lock(res_mtx);
    ASSERT_TRUE(res_cv.wait_for(lock, std::chrono::seconds(5),
                                [&] { return final_res.has_value(); }));
  }

  ASSERT_EQ(1, call_count.load());
  ASSERT_NE(nullptr, final_res->error_code());
  ASSERT_EQ(std::string("cancel"), *final_res->error_code());
  ASSERT_EQ(static_cast<size_t>(0), executor.active_request_count());

  executor.Shutdown();
}

TURBO_TEST(
    WinHttpConfigurator_SessionConfigurator_ShutdownDuringInitialInit_DoesNotLockRegistry) {
  ScopedConfiguratorReset guard;

  struct InitSyncState {
    std::mutex mtx;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
  } sync;

  struct ReleaseGuard {
    InitSyncState* s;
    ~ReleaseGuard() {
      {
        std::lock_guard<std::mutex> lock(s->mtx);
        s->release = true;
      }
      s->cv.notify_all();
    }
  } release_guard{&sync};

  auto slow_success_hook = [](TurboWinHttpHandle /*session_handle*/,
                              void* user_data) -> bool {
    auto* s = static_cast<InitSyncState*>(user_data);
    {
      std::lock_guard<std::mutex> lock(s->mtx);
      s->entered = true;
    }
    s->cv.notify_all();

    std::unique_lock<std::mutex> lock(s->mtx);
    s->cv.wait_for(lock, std::chrono::seconds(5), [&] { return s->release; });
    return true;
  };

  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 +slow_success_hook, &sync));

  TurboSessionManager manager;
  HINTERNET acquired = reinterpret_cast<HINTERNET>(1);
  std::string cfg_err;
  DWORD win32_err = ERROR_SUCCESS;

  std::thread t1([&]() { acquired = manager.AcquireSession(&cfg_err, &win32_err); });
  {
    std::unique_lock<std::mutex> lock(sync.mtx);
    ASSERT_TRUE(sync.cv.wait_for(lock, std::chrono::seconds(5),
                                 [&] { return sync.entered; }));
  }

  // Shutdown arrives while initial SessionConfigurator is still running.
  manager.Shutdown();
  {
    std::lock_guard<std::mutex> lock(sync.mtx);
    sync.release = true;
  }
  sync.cv.notify_all();
  t1.join();

  // Candidate session was discarded due to Shutdown epoch mismatch, so no
  // usable session was ever established and the registry must remain unlocked.
  ASSERT_EQ(nullptr, acquired);
  ASSERT_EQ(static_cast<DWORD>(ERROR_WINHTTP_SHUTDOWN), win32_err);
  ASSERT_FALSE(WinHttpConfiguratorRegistry::IsInitialized());
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 &NoOpSessionConfigurator, nullptr));
}

TURBO_TEST(
    WinHttpConfigurator_SessionConfigurator_SingleFlightSharesSuccessAndShutdownError) {
  // Subcase 1: Concurrent AcquireSession calls share a single successful init.
  {
    ScopedConfiguratorReset guard;

    struct SharedSuccessState {
      std::mutex mtx;
      std::condition_variable cv;
      int hook_calls = 0;
      bool entered = false;
      bool t2_entering = false;
      bool release = false;
    } state;

    struct ReleaseGuard {
      SharedSuccessState* s;
      ~ReleaseGuard() {
        {
          std::lock_guard<std::mutex> lock(s->mtx);
          s->release = true;
        }
        s->cv.notify_all();
      }
    } release_guard{&state};

    auto slow_ok_hook = [](TurboWinHttpHandle /*session_handle*/,
                           void* user_data) -> bool {
      auto* s = static_cast<SharedSuccessState*>(user_data);
      {
        std::lock_guard<std::mutex> lock(s->mtx);
        ++s->hook_calls;
        s->entered = true;
      }
      s->cv.notify_all();

      std::unique_lock<std::mutex> lock(s->mtx);
      s->cv.wait_for(lock, std::chrono::seconds(5), [&] { return s->release; });
      return true;
    };

    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                   +slow_ok_hook, &state));

    TurboSessionManager manager;
    HINTERNET res1 = nullptr;
    HINTERNET res2 = nullptr;

    std::thread t1([&]() { res1 = manager.AcquireSession(); });
    {
      std::unique_lock<std::mutex> lock(state.mtx);
      ASSERT_TRUE(state.cv.wait_for(lock, std::chrono::seconds(5),
                                    [&] { return state.entered; }));
    }

    std::thread t2([&]() {
      {
        std::lock_guard<std::mutex> lock(state.mtx);
        state.t2_entering = true;
      }
      state.cv.notify_all();
      res2 = manager.AcquireSession();
    });
    {
      std::unique_lock<std::mutex> lock(state.mtx);
      ASSERT_TRUE(state.cv.wait_for(lock, std::chrono::seconds(5),
                                    [&] { return state.t2_entering; }));
    }
    const auto park_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (manager.InitWaiterCount() < 1 &&
           std::chrono::steady_clock::now() < park_deadline) {
      std::this_thread::yield();
    }
    ASSERT_EQ(static_cast<size_t>(1), manager.InitWaiterCount());

    {
      std::lock_guard<std::mutex> lock(state.mtx);
      state.release = true;
    }
    state.cv.notify_all();

    t1.join();
    t2.join();

    ASSERT_EQ(1, state.hook_calls);
    ASSERT_NE(nullptr, res1);
    ASSERT_EQ(res1, res2);
    ASSERT_TRUE(WinHttpConfiguratorRegistry::IsInitialized());
    manager.Shutdown();
  }

  // Subcase 2: Concurrent waiter when Shutdown races during single-flight init
  // receives ERROR_WINHTTP_SHUTDOWN (never ERROR_SUCCESS) and leaves registry
  // unlocked.
  {
    ScopedConfiguratorReset guard;

    struct RaceState {
      std::mutex mtx;
      std::condition_variable cv;
      bool entered = false;
      bool t2_entering = false;
      bool release = false;
    } state;

    struct ReleaseGuard {
      RaceState* s;
      ~ReleaseGuard() {
        {
          std::lock_guard<std::mutex> lock(s->mtx);
          s->release = true;
        }
        s->cv.notify_all();
      }
    } release_guard{&state};

    auto slow_ok_hook = [](TurboWinHttpHandle /*session_handle*/,
                           void* user_data) -> bool {
      auto* s = static_cast<RaceState*>(user_data);
      {
        std::lock_guard<std::mutex> lock(s->mtx);
        s->entered = true;
      }
      s->cv.notify_all();

      std::unique_lock<std::mutex> lock(s->mtx);
      s->cv.wait_for(lock, std::chrono::seconds(5), [&] { return s->release; });
      return true;
    };

    ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                   +slow_ok_hook, &state));

    TurboSessionManager manager;
    HINTERNET res1 = reinterpret_cast<HINTERNET>(1);
    HINTERNET res2 = reinterpret_cast<HINTERNET>(1);
    std::string err1;
    std::string err2;
    DWORD win32_err1 = ERROR_SUCCESS;
    DWORD win32_err2 = ERROR_SUCCESS;

    std::thread t1([&]() { res1 = manager.AcquireSession(&err1, &win32_err1); });
    {
      std::unique_lock<std::mutex> lock(state.mtx);
      ASSERT_TRUE(state.cv.wait_for(lock, std::chrono::seconds(5),
                                    [&] { return state.entered; }));
    }

    std::thread t2([&]() {
      {
        std::lock_guard<std::mutex> lock(state.mtx);
        state.t2_entering = true;
      }
      state.cv.notify_all();
      res2 = manager.AcquireSession(&err2, &win32_err2);
    });
    {
      std::unique_lock<std::mutex> lock(state.mtx);
      ASSERT_TRUE(state.cv.wait_for(lock, std::chrono::seconds(5),
                                    [&] { return state.t2_entering; }));
    }
    const auto park_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (manager.InitWaiterCount() < 1 &&
           std::chrono::steady_clock::now() < park_deadline) {
      std::this_thread::yield();
    }
    ASSERT_EQ(static_cast<size_t>(1), manager.InitWaiterCount());

    manager.Shutdown();
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      state.release = true;
    }
    state.cv.notify_all();

    t1.join();
    t2.join();

    ASSERT_EQ(nullptr, res1);
    ASSERT_EQ(nullptr, res2);
    ASSERT_EQ(static_cast<DWORD>(ERROR_WINHTTP_SHUTDOWN), win32_err1);
    ASSERT_EQ(static_cast<DWORD>(ERROR_WINHTTP_SHUTDOWN), win32_err2);
    ASSERT_FALSE(WinHttpConfiguratorRegistry::IsInitialized());
  }
}

}  // namespace test
}  // namespace flutter_turbo_fetch
