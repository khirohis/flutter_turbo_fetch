#include "turbo_session_manager.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>

#include "test/loopback_http_server.h"
#include "test/test_assertions.h"

namespace flutter_turbo_fetch {
namespace test {

TURBO_TEST(TurboSessionManager_AcquireSession_ReusesSharedSession) {
  TurboSessionManager manager;

  HINTERNET session1 = manager.AcquireSession();
  ASSERT_NE(nullptr, session1);
  ASSERT_FALSE(manager.IsShutdown());

  // Repeated acquisition reuses the same shared session handle
  HINTERNET session2 = manager.AcquireSession();
  ASSERT_EQ(session1, session2);

  manager.Shutdown();
  ASSERT_TRUE(manager.IsShutdown());
}

TURBO_TEST(TurboSessionManager_AcquireSession_RecoversAfterShutdown) {
  TurboSessionManager manager;

  HINTERNET initial_session = manager.AcquireSession();
  ASSERT_NE(nullptr, initial_session);

  manager.Shutdown();
  ASSERT_TRUE(manager.IsShutdown());

  // Re-acquiring after Shutdown creates a new valid session handle
  HINTERNET recovered_session = manager.AcquireSession();
  ASSERT_NE(nullptr, recovered_session);
  ASSERT_FALSE(manager.IsShutdown());

  manager.Shutdown();
}

TURBO_TEST(
    TurboSessionManager_AcquireConnection_CachesPerOriginAndDistinguishesHostPort) {
  TurboSessionManager manager;

  auto conn1 = manager.AcquireConnection(L"example.com", 443);
  ASSERT_NE(nullptr, conn1);
  ASSERT_NE(nullptr, conn1->handle);
  ASSERT_EQ(static_cast<size_t>(1), manager.CachedConnectionCount());

  // Same host and port must reuse the cached connection handle
  auto conn1_again = manager.AcquireConnection(L"example.com", 443);
  ASSERT_NE(nullptr, conn1_again);
  ASSERT_EQ(conn1->handle, conn1_again->handle);
  ASSERT_EQ(static_cast<size_t>(1), manager.CachedConnectionCount());

  // Different port must allocate a separate connection handle
  auto conn_diff_port = manager.AcquireConnection(L"example.com", 8443);
  ASSERT_NE(nullptr, conn_diff_port);
  ASSERT_NE(nullptr, conn_diff_port->handle);
  ASSERT_NE(conn1->handle, conn_diff_port->handle);
  ASSERT_EQ(static_cast<size_t>(2), manager.CachedConnectionCount());

  // Different host must allocate a separate connection handle
  auto conn_diff_host = manager.AcquireConnection(L"api.example.com", 443);
  ASSERT_NE(nullptr, conn_diff_host);
  ASSERT_NE(nullptr, conn_diff_host->handle);
  ASSERT_NE(conn1->handle, conn_diff_host->handle);
  ASSERT_EQ(static_cast<size_t>(3), manager.CachedConnectionCount());

  manager.Shutdown();
}

TURBO_TEST(
    TurboSessionManager_AcquireConnection_EvictsWhenExceedingMaxCacheSize) {
  TurboSessionManager manager;

  const size_t total_origins = TurboSessionManager::kMaxCachedConnections + 5;
  for (size_t i = 0; i < total_origins; ++i) {
    const std::wstring host = L"host" + std::to_wstring(i) + L".example.com";
    auto conn = manager.AcquireConnection(host, 443);
    ASSERT_NE(nullptr, conn);
    ASSERT_NE(nullptr, conn->handle);
  }

  ASSERT_TRUE(manager.CachedConnectionCount() <=
              TurboSessionManager::kMaxCachedConnections);
  ASSERT_EQ(TurboSessionManager::kMaxCachedConnections,
            manager.CachedConnectionCount());

  manager.Shutdown();
}

TURBO_TEST(TurboSessionManager_Shutdown_ClearsConnectionCacheAndRecovers) {
  TurboSessionManager manager;

  auto conn_before = manager.AcquireConnection(L"example.com", 443);
  ASSERT_NE(nullptr, conn_before);
  ASSERT_EQ(static_cast<size_t>(1), manager.CachedConnectionCount());

  manager.Shutdown();
  ASSERT_TRUE(manager.IsShutdown());
  ASSERT_EQ(static_cast<size_t>(0), manager.CachedConnectionCount());

  // Re-acquiring after Shutdown transparently recreates session & connection
  auto conn_after = manager.AcquireConnection(L"example.com", 443);
  ASSERT_NE(nullptr, conn_after);
  ASSERT_NE(nullptr, conn_after->handle);
  ASSERT_FALSE(manager.IsShutdown());
  ASSERT_EQ(static_cast<size_t>(1), manager.CachedConnectionCount());

  manager.Shutdown();
}

TURBO_TEST(
    TurboSessionManager_AcquireConnection_LongHostAndMultiPortOrdering) {
  TurboSessionManager manager;

  const std::wstring long_host_a = L"very-long-subdomain-a.api.example.com";
  const std::wstring long_host_b = L"very-long-subdomain-b.api.example.com";

  auto a443 = manager.AcquireConnection(long_host_a, 443);
  auto a8443 = manager.AcquireConnection(long_host_a, 8443);
  auto b443 = manager.AcquireConnection(long_host_b, 443);

  ASSERT_NE(nullptr, a443);
  ASSERT_NE(nullptr, a8443);
  ASSERT_NE(nullptr, b443);
  ASSERT_EQ(static_cast<size_t>(3), manager.CachedConnectionCount());

  // Repeated lookups must hit exact cached entries
  ASSERT_EQ(a443->handle, manager.AcquireConnection(long_host_a, 443)->handle);
  ASSERT_EQ(a8443->handle,
            manager.AcquireConnection(long_host_a, 8443)->handle);
  ASSERT_EQ(b443->handle, manager.AcquireConnection(long_host_b, 443)->handle);
  ASSERT_EQ(static_cast<size_t>(3), manager.CachedConnectionCount());

  manager.Shutdown();
}

TURBO_TEST(
    TurboSessionManager_AcquireConnection_NormalizesAsciiHostCaseInCache) {
  TurboSessionManager manager;

  auto lower = manager.AcquireConnection(L"example.com", 443);
  auto upper = manager.AcquireConnection(L"Example.COM", 443);
  ASSERT_NE(nullptr, lower);
  ASSERT_NE(nullptr, upper);
  ASSERT_EQ(lower->handle, upper->handle);
  ASSERT_EQ(static_cast<size_t>(1), manager.CachedConnectionCount());

  manager.Shutdown();
}

TURBO_TEST(
    TurboSessionManager_AcquireConnection_PreservesWin32ErrorOnConnectFailure) {
  TurboSessionManager manager;

  std::string cfg_error;
  DWORD win32_error = ERROR_SUCCESS;
  // Empty host fails WinHttpConnect with ERROR_INVALID_PARAMETER.
  auto conn = manager.AcquireConnection(L"", 443, &cfg_error, &win32_error);
  ASSERT_EQ(nullptr, conn);
  ASSERT_TRUE(cfg_error.empty());
  ASSERT_NE(static_cast<DWORD>(ERROR_SUCCESS), win32_error);

  manager.Shutdown();
}

TURBO_TEST(TurboSessionManager_AcquireSession_UsesAsyncWinHttpMode) {
  LoopbackHttpServer server([](const RecordedHttpRequest& /*req*/) {
    return "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
  });

  TurboSessionManager manager;
  HINTERNET session = manager.AcquireSession();
  ASSERT_NE(nullptr, session);

  HINTERNET conn = WinHttpConnect(session, L"127.0.0.1", server.port(), 0);
  ASSERT_NE(nullptr, conn);
  ScopedWinHttpHandle conn_guard(conn);

  HINTERNET req = WinHttpOpenRequest(conn, L"GET", L"/async-check", nullptr,
                                     WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
  ASSERT_NE(nullptr, req);

  struct CallbackState {
    std::mutex mtx;
    std::condition_variable cv;
    bool send_complete = false;
    bool handle_closing = false;
  };
  auto state = std::make_shared<CallbackState>();
  auto pinned_owner =
      std::make_unique<std::shared_ptr<CallbackState>>(state);

  struct RequestCleanupGuard {
    HINTERNET handle = nullptr;
    bool callback_armed = false;
    std::shared_ptr<CallbackState> state;
    std::shared_ptr<CallbackState>* pinned_raw = nullptr;

    ~RequestCleanupGuard() {
      if (handle != nullptr) {
        WinHttpCloseHandle(handle);
        handle = nullptr;
      }
      if (callback_armed && state != nullptr) {
        std::unique_lock<std::mutex> lock(state->mtx);
        state->cv.wait_for(lock, std::chrono::seconds(2),
                           [&] { return state->handle_closing; });
        if (!state->handle_closing && pinned_raw != nullptr) {
          // Only safe if callback never fired (e.g. synchronous fallback).
          delete pinned_raw;
        }
      }
    }
  } req_cleanup{req, false, state, nullptr};

  DWORD_PTR ctx_val = reinterpret_cast<DWORD_PTR>(pinned_owner.get());
  ASSERT_TRUE(WinHttpSetOption(req, WINHTTP_OPTION_CONTEXT_VALUE, &ctx_val,
                               sizeof(ctx_val)) != FALSE);

  struct StatusHandler {
    static void CALLBACK OnStatus(HINTERNET /*h*/,
                                  DWORD_PTR context,
                                  DWORD status,
                                  LPVOID /*info*/,
                                  DWORD /*info_len*/) {
      if (context == 0) {
        return;
      }
      auto* holder = reinterpret_cast<std::shared_ptr<CallbackState>*>(context);
      auto s = *holder;
      if (status == WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE) {
        {
          std::lock_guard<std::mutex> lock(s->mtx);
          s->send_complete = true;
        }
        s->cv.notify_all();
      } else if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        {
          std::lock_guard<std::mutex> lock(s->mtx);
          s->handle_closing = true;
        }
        s->cv.notify_all();
        delete holder;
      }
    }
  };

  WINHTTP_STATUS_CALLBACK prev = WinHttpSetStatusCallback(
      req, &StatusHandler::OnStatus,
      WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0);
  ASSERT_NE(WINHTTP_INVALID_STATUS_CALLBACK, prev);
  // Ownership of pinned holder transfers to StatusHandler::OnStatus once armed.
  req_cleanup.pinned_raw = pinned_owner.release();
  req_cleanup.callback_armed = true;

  BOOL send_ok = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                    WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
  ASSERT_TRUE(send_ok != FALSE);

  // WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE is only delivered when the
  // session was opened with WINHTTP_FLAG_ASYNC.
  bool got_send_complete = false;
  {
    std::unique_lock<std::mutex> lock(state->mtx);
    got_send_complete = state->cv.wait_for(
        lock, std::chrono::seconds(2), [&] { return state->send_complete; });
  }

  WinHttpCloseHandle(req);
  req_cleanup.handle = nullptr;

  bool got_handle_closing = false;
  {
    std::unique_lock<std::mutex> lock(state->mtx);
    got_handle_closing = state->cv.wait_for(
        lock, std::chrono::seconds(2), [&] { return state->handle_closing; });
  }
  if (got_handle_closing) {
    req_cleanup.pinned_raw = nullptr;
    req_cleanup.callback_armed = false;
  }

  server.Stop();
  manager.Shutdown();

  ASSERT_TRUE(got_send_complete);
  ASSERT_TRUE(got_handle_closing);
}

}  // namespace test
}  // namespace flutter_turbo_fetch

