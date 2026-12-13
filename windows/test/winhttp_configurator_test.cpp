// Include the public C API header BEFORE <windows.h> and <winhttp.h> to
// verify at compile time that it does not depend on or pollute WinSDK headers.
#include "include/flutter_turbo_fetch/flutter_turbo_fetch_plugin_c_api.h"

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cwchar>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>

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
  bool finished = cv.wait_for(lock, std::chrono::seconds(5),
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
  ScopedConfiguratorReset guard;

  int session_ctx_1 = 1;
  int session_ctx_2 = 2;
  int request_ctx_1 = 10;
  int request_ctx_2 = 20;

  // Registration order is independent (request first, then session).
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                 &NoOpRequestConfigurator, &request_ctx_1));
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 &NoOpSessionConfigurator, &session_ctx_1));

  // Overwriting before first session creation is allowed.
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 &NoOpSessionConfigurator, &session_ctx_2));
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                 &NoOpRequestConfigurator, &request_ctx_2));

  // Resetting one slot to nullptr does not affect the other slot.
  ASSERT_EQ(kTurboWinHttpOk,
            FlutterTurboFetchWinHttpSetSessionConfigurator(nullptr, nullptr));

  auto req_entry = WinHttpConfiguratorRegistry::GetRequestConfigurator();
  ASSERT_EQ(&NoOpRequestConfigurator, req_entry.fn);
  ASSERT_EQ(static_cast<void*>(&request_ctx_2), req_entry.user_data);

  // Resetting request slot independently leaves both unset.
  ASSERT_EQ(kTurboWinHttpOk,
            FlutterTurboFetchWinHttpSetRequestConfigurator(nullptr, nullptr));
  req_entry = WinHttpConfiguratorRegistry::GetRequestConfigurator();
  ASSERT_EQ(nullptr, req_entry.fn);
  ASSERT_EQ(nullptr, req_entry.user_data);
}

TURBO_TEST(
    WinHttpConfigurator_NullConfiguratorWithNonNullUserData_ReturnsInvalidArgument) {
  ScopedConfiguratorReset guard;

  int dummy_ctx = 42;
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetSessionConfigurator(
                                 &NoOpSessionConfigurator, &dummy_ctx));
  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                 &NoOpRequestConfigurator, &dummy_ctx));

  // Before initialization: nullptr configurator with non-null user_data must fail
  // without clobbering existing registrations.
  ASSERT_EQ(kTurboWinHttpInvalidArgument,
            FlutterTurboFetchWinHttpSetSessionConfigurator(nullptr, &dummy_ctx));
  ASSERT_EQ(kTurboWinHttpInvalidArgument,
            FlutterTurboFetchWinHttpSetRequestConfigurator(nullptr, &dummy_ctx));

  auto req_entry = WinHttpConfiguratorRegistry::GetRequestConfigurator();
  ASSERT_EQ(&NoOpRequestConfigurator, req_entry.fn);
  ASSERT_EQ(static_cast<void*>(&dummy_ctx), req_entry.user_data);

  // After initialization: invalid argument check still takes precedence.
  TurboSessionManager manager;
  ASSERT_NE(nullptr, manager.AcquireSession());
  ASSERT_EQ(kTurboWinHttpInvalidArgument,
            FlutterTurboFetchWinHttpSetSessionConfigurator(nullptr, &dummy_ctx));
  ASSERT_EQ(kTurboWinHttpInvalidArgument,
            FlutterTurboFetchWinHttpSetRequestConfigurator(nullptr, &dummy_ctx));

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

    DWORD sec_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA;
    return WinHttpSetOption(request_handle, WINHTTP_OPTION_SECURITY_FLAGS,
                            &sec_flags, sizeof(sec_flags)) != FALSE;
  };

  ASSERT_EQ(kTurboWinHttpOk, FlutterTurboFetchWinHttpSetRequestConfigurator(
                                 +req_hook, &captured));

  TurboSessionManager manager;
  auto conn = manager.AcquireConnection(L"example.com", 8443);
  ASSERT_NE(nullptr, conn);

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

  manager.Shutdown();
}

TURBO_TEST(
    WinHttpConfigurator_PrepareRequestHandle_RespectsSessionTimeoutsAndEnforcesPluginConstraints) {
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

}  // namespace test
}  // namespace flutter_turbo_fetch
