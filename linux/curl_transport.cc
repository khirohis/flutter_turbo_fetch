#include "curl_transport.h"

#include <algorithm>
#include <exception>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "curl_configurator_registry.h"

namespace flutter_turbo_fetch {

namespace {

constexpr int kMaxPollTimeoutMs = 1000;

struct EasyPoolGuard {
  std::vector<CURL*>& pool;
  ~EasyPoolGuard() {
    for (CURL* easy : pool) {
      if (easy != nullptr) {
        curl_easy_cleanup(easy);
      }
    }
    pool.clear();
  }
};

bool TryMultiplySize(size_t a, size_t b, size_t* out) {
  if (a != 0 && b > std::numeric_limits<size_t>::max() / a) {
    return false;
  }
  *out = a * b;
  return true;
}

template <typename ReturnT, typename Fn>
ReturnT RunGuardedCallback(CurlRequestContext* ctx,
                           ReturnT error_return,
                           const char* fallback_msg,
                           Fn&& fn) {
  try {
    return fn();
  } catch (const std::exception& e) {
    ctx->RecordCallbackException(e.what());
    return error_return;
  } catch (...) {
    ctx->RecordCallbackException(fallback_msg);
    return error_return;
  }
}

}  // namespace

CurlMultiTransport::CurlMultiTransport(TurboSessionManager& session_manager)
    : session_manager_(session_manager) {}

CurlMultiTransport::~CurlMultiTransport() { Shutdown(); }

bool CurlMultiTransport::Enqueue(
    ValidatedCurlRequest request,
    std::shared_ptr<CurlRequestContext> ctx,
    std::function<void(TurboHttpResponse)> on_complete,
    bool* out_should_wakeup,
    bool* out_start_failed,
    std::string* out_error_message) {
  if (out_should_wakeup != nullptr) {
    *out_should_wakeup = false;
  }
  if (out_start_failed != nullptr) {
    *out_start_failed = false;
  }
  if (out_error_message != nullptr) {
    out_error_message->clear();
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (stop_requested_) {
    return false;
  }

  const bool was_empty = pending_requests_.empty();
  try {
    pending_requests_.push_back(PendingRequest{
        std::move(request), std::move(ctx), std::move(on_complete)});
  } catch (const std::exception& e) {
    if (out_start_failed != nullptr) {
      *out_start_failed = true;
    }
    if (out_error_message != nullptr) {
      *out_error_message = e.what();
    }
    return false;
  } catch (...) {
    if (out_start_failed != nullptr) {
      *out_start_failed = true;
    }
    if (out_error_message != nullptr) {
      *out_error_message = "Failed to enqueue libcurl request.";
    }
    return false;
  }

  if (!EnsureEventLoopStartedLocked(out_error_message)) {
    pending_requests_.pop_back();
    has_pending_or_stop_.store(!pending_requests_.empty() || stop_requested_,
                               std::memory_order_release);
    if (out_start_failed != nullptr) {
      *out_start_failed = true;
    }
    return false;
  }

  has_pending_or_stop_.store(true, std::memory_order_release);
  idle_cv_.notify_one();

  // Only issue a wakeup syscall on the empty -> non-empty transition to
  // avoid redundant wakeups during burst concurrent submissions.
  if (out_should_wakeup != nullptr) {
    *out_should_wakeup = was_empty;
  }
  return true;
}

void CurlMultiTransport::Wakeup() { session_manager_.Wakeup(); }

void CurlMultiTransport::WakeupForCancel() {
  cancel_requested_.store(true, std::memory_order_release);
  idle_cv_.notify_all();
  session_manager_.Wakeup();
}

bool CurlMultiTransport::IsOnEventLoopThread() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return event_loop_started_ && !event_loop_exited_ &&
         event_loop_thread_id_ == std::this_thread::get_id();
}

bool CurlMultiTransport::Shutdown() {
  bool is_event_loop_thread = false;
  std::thread thread_to_join;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_requested_ = true;
    has_pending_or_stop_.store(true, std::memory_order_release);
    is_event_loop_thread =
        event_loop_started_ && !event_loop_exited_ &&
        event_loop_thread_id_ == std::this_thread::get_id();
    if (!is_event_loop_thread && event_loop_thread_.joinable()) {
      thread_to_join = std::move(event_loop_thread_);
    }
  }

  idle_cv_.notify_all();
  session_manager_.Wakeup();

  // Reentrant Shutdown() from inside a completion callback or configurator
  // hook running on the event-loop thread cannot join itself without
  // deadlocking / std::terminate(). Final join happens on external Shutdown()
  // or destructor.
  if (is_event_loop_thread) {
    return false;
  }

  if (thread_to_join.joinable()) {
    thread_to_join.join();
  }

  std::deque<PendingRequest> orphaned_pending;
  bool perform_teardown = false;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (event_loop_started_) {
      shutdown_cv_.wait(lock, [&] { return event_loop_exited_; });
    }
    if (!teardown_started_) {
      teardown_started_ = true;
      perform_teardown = true;
      orphaned_pending.swap(pending_requests_);
    } else {
      shutdown_cv_.wait(lock, [&] { return teardown_done_; });
      return true;
    }
  }

  if (perform_teardown) {
    for (auto& pending : orphaned_pending) {
      try {
        pending.on_complete(MakeCancelResponse());
      } catch (...) {
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      teardown_done_ = true;
      shutdown_cv_.notify_all();
    }
  }
  return true;
}

// static
struct curl_slist* CurlMultiTransport::BuildCurlHeaderList(
    const ValidatedCurlRequest& request) {
  struct curl_slist* list = nullptr;
  auto append_or_cleanup = [&](const char* item) -> bool {
    struct curl_slist* next = curl_slist_append(list, item);
    if (next == nullptr) {
      curl_slist_free_all(list);
      list = nullptr;
      return false;
    }
    list = next;
    return true;
  };

  std::string line;
  for (const auto& [key, val] : request.headers) {
    line.clear();
    if (val.empty() || TrimAsciiView(val).empty()) {
      // libcurl interprets "Name:" / "Name: " / whitespace-only values as
      // header removal; "Name;" explicitly transmits an empty-value header.
      line.reserve(key.size() + 1);
      line.append(key);
      line.push_back(';');
    } else {
      line.reserve(key.size() + 2 + val.size());
      line.append(key);
      line.append(": ");
      line.append(val);
    }
    if (!append_or_cleanup(line.c_str())) {
      return nullptr;
    }
  }
  // Suppress libcurl's automatic "Expect: 100-continue" delay unless requested.
  if (!request.has_expect_header && !append_or_cleanup("Expect:")) {
    return nullptr;
  }
  return list;
}

// static
TurboHttpResponse CurlMultiTransport::BuildFinalResponse(
    long status_code,
    CURLcode res,
    CurlRequestContext& ctx) {
  // Defensive Stage 1 finalization if headers ended without a blank line.
  if (res == CURLE_OK && !ctx.headers_terminated &&
      !ctx.IsInformationalResponse() && ctx.current_status_code != 0) {
    ctx.FinalizeHeaders();
  }

  // Path-independent priority (native-layer.md §5.1 & linux-native-layer.md §3):
  // maxResponseBytesExceeded -> phase timeout -> cancel -> callback exception
  // (on callback-aborted / OK outcomes) -> standard CURLcode -> unknown.
  if (ctx.is_exceeded_limit.load(std::memory_order_relaxed)) {
    const int64_t limit = ctx.max_response_bytes.value_or(0);
    return MakeMaxResponseBytesExceededResponse(limit,
                                                ctx.exceeded_observed_bytes);
  }

  if (ctx.timed_out_error_code != nullptr) {
    auto [err_code, err_msg] = ClassifyCurlError(
        res, false, ctx.phase, ctx.timed_out_error_code);
    return MakeErrorResponse(err_code, err_msg);
  }

  if (ctx.is_canceled.load(std::memory_order_acquire)) {
    return MakeCancelResponse();
  }

  const bool has_callback_exception =
      ctx.callback_exception.load(std::memory_order_relaxed);
  if (has_callback_exception &&
      (res == CURLE_OK || res == CURLE_WRITE_ERROR ||
       res == CURLE_ABORTED_BY_CALLBACK)) {
    const std::string_view msg =
        ctx.callback_exception_message.empty()
            ? std::string_view("Unexpected native callback exception.")
            : std::string_view(ctx.callback_exception_message);
    return MakeErrorResponse(TurboErrorCodes::kUnknown, msg);
  }

  if (res != CURLE_OK) {
    auto [err_code, err_msg] = ClassifyCurlError(res, false, ctx.phase, nullptr);
    return MakeErrorResponse(err_code, err_msg);
  }

  if (has_callback_exception) {
    const std::string_view msg =
        ctx.callback_exception_message.empty()
            ? std::string_view("Unexpected native callback exception.")
            : std::string_view(ctx.callback_exception_message);
    return MakeErrorResponse(TurboErrorCodes::kUnknown, msg);
  }

  if (ctx.max_response_bytes.has_value() &&
      static_cast<uint64_t>(ctx.response_body.size()) >
          static_cast<uint64_t>(*ctx.max_response_bytes)) {
    const int64_t actual = static_cast<int64_t>(ctx.response_body.size());
    ctx.response_body.clear();
    return MakeMaxResponseBytesExceededResponse(*ctx.max_response_bytes,
                                                actual);
  }

  return TurboHttpResponse(static_cast<int64_t>(status_code),
                           std::move(ctx.status_message),
                           std::move(ctx.response_headers),
                           std::move(ctx.response_body));
}

// static
size_t CurlMultiTransport::HeaderCallback(char* buffer,
                                          size_t size,
                                          size_t nitems,
                                          void* userdata) {
  size_t total_size = 0;
  if (!TryMultiplySize(size, nitems, &total_size)) {
    return 0;
  }
  auto* ctx = static_cast<CurlRequestContext*>(userdata);
  if (ctx == nullptr) {
    return total_size;
  }
  return RunGuardedCallback<size_t>(
      ctx, 0, "Unexpected exception in header callback.", [&]() -> size_t {
        if (ctx->easy_handle != nullptr) {
          long req_size = 0;
          if (curl_easy_getinfo(ctx->easy_handle, CURLINFO_REQUEST_SIZE,
                                &req_size) == CURLE_OK &&
              req_size > ctx->last_request_size) {
            ctx->last_request_size = req_size;
          }
        }
        const auto now =
            (ctx->has_receive_timeout() || ctx->has_send_timeout())
                ? std::chrono::steady_clock::now()
                : std::chrono::steady_clock::time_point{};
        return ctx->OnHeaderLine(std::string_view(buffer, total_size), now)
                   ? total_size
                   : 0;
      });
}

// static
size_t CurlMultiTransport::WriteCallback(char* ptr,
                                         size_t size,
                                         size_t nmemb,
                                         void* userdata) {
  size_t total_size = 0;
  if (!TryMultiplySize(size, nmemb, &total_size)) {
    return 0;
  }
  auto* ctx = static_cast<CurlRequestContext*>(userdata);
  if (ctx == nullptr) {
    return total_size;
  }
  return RunGuardedCallback<size_t>(
      ctx, 0, "Unexpected exception in write callback.", [&]() -> size_t {
        const auto now = ctx->has_receive_timeout()
                             ? std::chrono::steady_clock::now()
                             : std::chrono::steady_clock::time_point{};
        return ctx->OnBodyChunk(reinterpret_cast<const uint8_t*>(ptr),
                                total_size, now)
                   ? total_size
                   : 0;
      });
}

// static
int CurlMultiTransport::XferInfoCallback(void* clientp,
                                         curl_off_t /*dltotal*/,
                                         curl_off_t dlnow,
                                         curl_off_t ultotal,
                                         curl_off_t ulnow) {
  auto* ctx = static_cast<CurlRequestContext*>(clientp);
  if (ctx == nullptr) {
    return 0;
  }
  return RunGuardedCallback<int>(
      ctx, 1, "Unexpected exception in progress callback.", [&]() -> int {
        const auto now = std::chrono::steady_clock::now();
        bool connect_completed = false;
        if (ctx->easy_handle != nullptr) {
          long redirect_count = 0;
          curl_off_t pretransfer_time_us = 0;
          long request_size = 0;
          const bool got_redir =
              curl_easy_getinfo(ctx->easy_handle, CURLINFO_REDIRECT_COUNT,
                                &redirect_count) == CURLE_OK;
          const bool got_pretransfer =
              curl_easy_getinfo(ctx->easy_handle, CURLINFO_PRETRANSFER_TIME_T,
                                &pretransfer_time_us) == CURLE_OK;
          const bool got_req_size =
              curl_easy_getinfo(ctx->easy_handle, CURLINFO_REQUEST_SIZE,
                                &request_size) == CURLE_OK;

          if (got_redir && redirect_count > ctx->last_redirect_count) {
            // Capture the prior hop's request_size as baseline BEFORE updating
            // last_request_size so that if libcurl already reused an existing
            // Keep-Alive / HTTP/2 connection and sent the next hop's request
            // headers before this callback fired, request_size > baseline
            // immediately transitions out of kConnecting.
            ctx->ResetForRedirectHop(redirect_count,
                                     got_pretransfer ? pretransfer_time_us : 0,
                                     ctx->last_request_size, now);
          }

          if (got_req_size && request_size > ctx->last_request_size) {
            ctx->last_request_size = request_size;
          }

          if (ctx->phase == ExecutionPhase::kConnecting) {
            if (got_pretransfer) {
              // Use PRETRANSFER_TIME_T delta against redirect baseline so TLS
              // handshake stays within kConnecting (connectionTimeout) and
              // accumulated values from prior hops do not falsely mark the new
              // hop as connected.
              if (pretransfer_time_us < ctx->redirect_baseline_pretransfer_us) {
                ctx->redirect_baseline_pretransfer_us = pretransfer_time_us;
              }
              if (pretransfer_time_us > ctx->redirect_baseline_pretransfer_us) {
                connect_completed = true;
              }
            }
            if (got_req_size &&
                request_size > ctx->redirect_baseline_request_size) {
              connect_completed = true;
            }
          }
        }
        return ctx->OnProgress(dlnow, ulnow, ultotal, connect_completed, now)
                   ? 0
                   : 1;
      });
}

// static
CURL* CurlMultiTransport::AcquireEasyHandle(std::vector<CURL*>& pool) {
  if (!pool.empty()) {
    CURL* easy = pool.back();
    pool.pop_back();
    return easy;
  }
  return curl_easy_init();
}

// static
void CurlMultiTransport::ReleaseEasyHandle(std::vector<CURL*>& pool,
                                           CURL* easy,
                                           bool reusable) {
  if (easy == nullptr) {
    return;
  }
  if (reusable && pool.size() < kMaxPooledEasyHandles) {
    // Reset immediately so no option retains pointers into finished contexts.
    curl_easy_reset(easy);
    pool.push_back(easy);
    return;
  }
  curl_easy_cleanup(easy);
}

// static
CURL* CurlMultiTransport::ConfigureEasyHandle(
    CURL* curl,
    ValidatedCurlRequest& request,
    InFlightRequest& in_flight,
    std::chrono::steady_clock::time_point now,
    std::string* out_error_message) {
  if (out_error_message != nullptr) {
    out_error_message->clear();
  }
  if (curl == nullptr) {
    return nullptr;
  }

  CurlRequestContext& ctx = *in_flight.ctx;
  ctx.InitializeFromRequest(request, now);
  ctx.easy_handle = curl;
  in_flight.has_timeout = ctx.has_any_timeout();

  // 1. Apply default easy-handle options before invoking any registered
  //    request configurator so user hooks can customize non-invariant options
  //    (HTTP version, TLS/pinning/mTLS/CA, proxies, MAXREDIRS, default
  //    connect timeout, debug-only TLS verification overrides, etc.).
  curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2_0);
  curl_easy_setopt(curl, CURLOPT_PIPEWAIT, 1L);
  curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, kCurlReceiveBufferSizeBytes);
  if (request.follow_redirects) {
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, kMaxRedirects);
  }

  if (!request.has_accept_encoding_header) {
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  }

  // Default to strict TLS verification; a debug configurator may override
  // these before the deprecated allow_bad_certificates check below.
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

  const bool has_non_empty_body =
      request.body.has_value() && !request.body->empty();
  const bool is_post = (request.method == "POST");
  const bool is_head = (request.method == "HEAD");
  const bool is_get = (request.method == "GET");

  if (is_post) {
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    if (!has_non_empty_body) {
      // Explicitly set zero body length so libcurl never reads from stdin.
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "");
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                       static_cast<curl_off_t>(0));
    }
  } else if (is_head) {
    curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
  } else if (!is_get) {
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, request.method.c_str());
  }

  if (has_non_empty_body && !is_head && !is_get) {
    in_flight.request_body = std::move(*request.body);
    curl_easy_setopt(
        curl, CURLOPT_POSTFIELDS,
        reinterpret_cast<const char*>(in_flight.request_body.data()));
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                     static_cast<curl_off_t>(in_flight.request_body.size()));
  }

  const bool expects_header_list =
      !request.headers.empty() || !request.has_expect_header;
  in_flight.header_list = BuildCurlHeaderList(request);
  if (expects_header_list && in_flight.header_list == nullptr) {
    ctx.easy_handle = nullptr;
    return nullptr;
  }
  if (in_flight.header_list != nullptr) {
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, in_flight.header_list);
  }

  // 2. Run registered per-request configurator under RequestConfigurationScope
  //    so reentrant registration attempts never deadlock and fail closed.
  {
    CurlConfiguratorRegistry::RequestConfigurationScope config_scope;
    const auto& entry = config_scope.entry();
    if (entry.fn != nullptr) {
      const std::string host(
          request.url.data() + request.url_meta.host_offset,
          request.url_meta.host_length);
      std::string path_and_query;
      if (request.url_meta.path_and_query_length == 0) {
        path_and_query = "/";
      } else {
        std::string_view pq_view(
            request.url.data() + request.url_meta.path_and_query_offset,
            request.url_meta.path_and_query_length);
        if (pq_view.front() == '?') {
          path_and_query.reserve(1 + pq_view.size());
          path_and_query.push_back('/');
          path_and_query.append(pq_view.data(), pq_view.size());
        } else {
          path_and_query.assign(pq_view.data(), pq_view.size());
        }
      }

      TurboCurlRequestInfo info{};
      info.struct_size = sizeof(TurboCurlRequestInfo);
      info.url = request.url.c_str();
      info.host = host.c_str();
      info.port = request.url_meta.port;
      info.is_https = request.url_meta.is_https;
      info.method = request.method.c_str();
      info.path_and_query = path_and_query.c_str();

      bool hook_ok = false;
      std::string hook_error;
      try {
        hook_ok = entry.fn(curl, &info, entry.user_data);
        if (!hook_ok) {
          hook_error =
              "libcurl request configurator returned false before sending "
              "request.";
        }
      } catch (const std::exception& e) {
        hook_ok = false;
        hook_error =
            std::string("libcurl request configurator threw an exception: ") +
            e.what();
      } catch (...) {
        hook_ok = false;
        hook_error =
            "libcurl request configurator threw an unknown exception.";
      }

      if (!hook_ok) {
        ctx.easy_handle = nullptr;
        if (out_error_message != nullptr) {
          *out_error_message = std::move(hook_error);
        }
        return nullptr;
      }
    }
  }

  // 3. Enforce mandatory plugin invariants after the configurator runs.
#if LIBCURL_VERSION_NUM >= 0x075500
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                   CURLPROTO_HTTP | CURLPROTO_HTTPS);
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                   CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION,
                   request.follow_redirects ? 1L : 0L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

  // When connectTimeoutMs is explicitly specified on the request, always
  // apply CURLOPT_CONNECTTIMEOUT_MS: positive values clamp to INT_MAX ms,
  // while <= 0 passes 0L to reset any configurator-configured connect timeout
  // back to libcurl's built-in 300s default (and disables the plugin timer).
  if (request.connect_timeout_ms.has_value()) {
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     ClampCurlTimeoutMs(*request.connect_timeout_ms));
  }

  if (request.allow_bad_certificates) {
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
  }

  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION,
                   &CurlMultiTransport::HeaderCallback);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,
                   &CurlMultiTransport::WriteCallback);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);

  // Only enable the per-chunk progress callback when phase timeouts are active;
  // cancellations are handled directly by the event loop on wakeup.
  if (in_flight.has_timeout) {
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                     &CurlMultiTransport::XferInfoCallback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  } else {
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, nullptr);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, nullptr);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
  }

  return curl;
}

// static
int CurlMultiTransport::ComputePollTimeoutMs(
    const EventLoopState& state,
    std::chrono::steady_clock::time_point now) {
  if (state.in_flight.empty() || state.timed_in_flight_count == 0) {
    return kMaxPollTimeoutMs;
  }

  int timeout_ms = kMaxPollTimeoutMs;
  for (const auto& [easy, entry] : state.in_flight) {
    (void)easy;
    if (!entry->has_timeout) {
      continue;
    }
    std::optional<int> remaining = entry->ctx->RemainingTimeoutMs(now);
    if (remaining.has_value()) {
      timeout_ms = std::min(timeout_ms, *remaining);
      if (timeout_ms == 0) {
        return 0;
      }
    }
  }
  return timeout_ms;
}

// static
void CurlMultiTransport::EnqueueOrInvokeDirect(
    EventLoopState& state,
    std::function<void(TurboHttpResponse)> cb,
    TurboHttpResponse response) {
  if (!cb) {
    return;
  }
  try {
    state.completed_callbacks.emplace_back(std::move(cb), std::move(response));
  } catch (...) {
    try {
      cb(std::move(response));
    } catch (...) {
    }
  }
}

// static
void CurlMultiTransport::FlushCallbacks(EventLoopState& state) {
  for (auto& [cb, response] : state.completed_callbacks) {
    try {
      cb(std::move(response));
    } catch (...) {
    }
  }
  state.completed_callbacks.clear();
}

// static
void CurlMultiTransport::CompleteInFlightEntry(
    EventLoopState& state,
    CURL* easy,
    std::unique_ptr<InFlightRequest> entry,
    CURLcode res) {
  // If a configurator-only connect timeout fired on a redirect hop while
  // XferInfoCallback was disabled, ensure phase reflects kConnecting only when
  // the next hop has not yet connected or delivered a status line.
  if (res == CURLE_OPERATION_TIMEDOUT && !entry->has_timeout &&
      entry->ctx->IsRedirectIntermediate()) {
    long redirect_count = 0;
    curl_off_t pretransfer_time_us = 0;
    if (curl_easy_getinfo(easy, CURLINFO_REDIRECT_COUNT, &redirect_count) ==
            CURLE_OK &&
        redirect_count > entry->ctx->last_redirect_count &&
        curl_easy_getinfo(easy, CURLINFO_PRETRANSFER_TIME_T,
                          &pretransfer_time_us) == CURLE_OK &&
        pretransfer_time_us == 0) {
      entry->ctx->phase = ExecutionPhase::kConnecting;
    }
  }

  long status_code = 0;
  curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status_code);
  TurboHttpResponse response =
      BuildFinalResponse(status_code, res, *entry->ctx);
  entry->ctx->easy_handle = nullptr;
  curl_multi_remove_handle(state.multi_handle, easy);
  ReleaseEasyHandle(state.easy_pool, easy, /*reusable=*/true);
  if (entry->has_timeout && state.timed_in_flight_count > 0) {
    --state.timed_in_flight_count;
  }
  EnqueueOrInvokeDirect(state, std::move(entry->on_complete),
                        std::move(response));
}

void CurlMultiTransport::RegisterPendingBatch(
    EventLoopState& state,
    std::deque<PendingRequest>& batch,
    bool should_stop) {
  if (batch.empty()) {
    return;
  }

  for (auto& pending : batch) {
    if (pending.ctx->is_canceled.load(std::memory_order_acquire) ||
        should_stop) {
      EnqueueOrInvokeDirect(state, std::move(pending.on_complete),
                            MakeCancelResponse());
      continue;
    }

    // Lazily acquire CURLM only for the first non-canceled request so
    // pre-canceled requests never trigger curl_global_init or lock the
    // configurator registry.
    if (state.multi_handle == nullptr) {
      state.multi_handle = session_manager_.AcquireMultiHandle();
      if (state.multi_handle == nullptr) {
        EnqueueOrInvokeDirect(
            state, std::move(pending.on_complete),
            MakeErrorResponse(TurboErrorCodes::kUnknown,
                              "Failed to initialize CURLM handle."));
        continue;
      }
    }

    CURL* acquired_easy = nullptr;
    bool added_to_multi = false;
    std::shared_ptr<CurlRequestContext> ctx_ref = pending.ctx;
    std::unique_ptr<InFlightRequest> in_flight_req;
    auto recover_callback = [&]() -> std::function<void(TurboHttpResponse)> {
      if (in_flight_req != nullptr && in_flight_req->on_complete) {
        return std::move(in_flight_req->on_complete);
      }
      if (pending.on_complete) {
        return std::move(pending.on_complete);
      }
      return nullptr;
    };
    try {
      in_flight_req = std::make_unique<InFlightRequest>();
      in_flight_req->ctx = std::move(pending.ctx);
      in_flight_req->on_complete = std::move(pending.on_complete);

      std::string config_error;
      acquired_easy = AcquireEasyHandle(state.easy_pool);
      const auto init_now = std::chrono::steady_clock::now();
      CURL* easy = ConfigureEasyHandle(acquired_easy, pending.request,
                                       *in_flight_req, init_now, &config_error);
      if (easy == nullptr) {
        ReleaseEasyHandle(state.easy_pool, acquired_easy, /*reusable=*/false);
        acquired_easy = nullptr;
        // Enforce cancel > unknown priority if concurrent CancelRequest() or
        // reentrant Shutdown() arrived during configurator execution.
        if (in_flight_req->ctx->is_canceled.load(std::memory_order_acquire)) {
          EnqueueOrInvokeDirect(state, std::move(in_flight_req->on_complete),
                                MakeCancelResponse());
        } else {
          EnqueueOrInvokeDirect(
              state, std::move(in_flight_req->on_complete),
              MakeErrorResponse(
                  TurboErrorCodes::kUnknown,
                  config_error.empty() ? "Failed to initialize CURL handle."
                                       : config_error));
        }
        continue;
      }

      // Re-check cancellation in case the configurator hook invoked Shutdown()
      // or CancelRequest() reentrantly.
      if (in_flight_req->ctx->is_canceled.load(std::memory_order_acquire)) {
        in_flight_req->ctx->easy_handle = nullptr;
        ReleaseEasyHandle(state.easy_pool, easy, /*reusable=*/false);
        acquired_easy = nullptr;
        EnqueueOrInvokeDirect(state, std::move(in_flight_req->on_complete),
                              MakeCancelResponse());
        continue;
      }

      // Measure start_time individually AFTER the configurator hook completes so
      // slow hooks never consume connectTimeoutMs.
      in_flight_req->ctx->ResetStartTime(std::chrono::steady_clock::now());

      CURLMcode add_res = curl_multi_add_handle(state.multi_handle, easy);
      if (add_res != CURLM_OK) {
        in_flight_req->ctx->easy_handle = nullptr;
        ReleaseEasyHandle(state.easy_pool, easy, /*reusable=*/false);
        acquired_easy = nullptr;
        EnqueueOrInvokeDirect(
            state, std::move(in_flight_req->on_complete),
            MakeErrorResponse(TurboErrorCodes::kUnknown,
                              curl_multi_strerror(add_res)));
        continue;
      }
      added_to_multi = true;

      // Reserve the map slot before moving |in_flight_req| so an allocation
      // failure in unordered_map::emplace() never drops |on_complete|.
      const bool has_timeout = in_flight_req->has_timeout;
      auto [it, inserted] =
          state.in_flight.emplace(easy, std::unique_ptr<InFlightRequest>{});
      (void)inserted;
      it->second = std::move(in_flight_req);
      if (has_timeout) {
        ++state.timed_in_flight_count;
      }
    } catch (const std::exception& e) {
      if (acquired_easy != nullptr) {
        if (ctx_ref != nullptr) {
          ctx_ref->easy_handle = nullptr;
        }
        if (added_to_multi && state.multi_handle != nullptr) {
          curl_multi_remove_handle(state.multi_handle, acquired_easy);
        }
        ReleaseEasyHandle(state.easy_pool, acquired_easy, /*reusable=*/false);
      }
      auto fallback_cb = recover_callback();
      if (ctx_ref != nullptr &&
          ctx_ref->is_canceled.load(std::memory_order_acquire)) {
        EnqueueOrInvokeDirect(state, std::move(fallback_cb),
                              MakeCancelResponse());
      } else {
        EnqueueOrInvokeDirect(
            state, std::move(fallback_cb),
            MakeErrorResponse(TurboErrorCodes::kUnknown, e.what()));
      }
    } catch (...) {
      if (acquired_easy != nullptr) {
        if (ctx_ref != nullptr) {
          ctx_ref->easy_handle = nullptr;
        }
        if (added_to_multi && state.multi_handle != nullptr) {
          curl_multi_remove_handle(state.multi_handle, acquired_easy);
        }
        ReleaseEasyHandle(state.easy_pool, acquired_easy, /*reusable=*/false);
      }
      auto fallback_cb = recover_callback();
      if (ctx_ref != nullptr &&
          ctx_ref->is_canceled.load(std::memory_order_acquire)) {
        EnqueueOrInvokeDirect(state, std::move(fallback_cb),
                              MakeCancelResponse());
      } else {
        EnqueueOrInvokeDirect(
            state, std::move(fallback_cb),
            MakeErrorResponse(TurboErrorCodes::kUnknown,
                              "Unexpected native allocation failure."));
      }
    }
  }
}

// static
void CurlMultiTransport::AbortInactiveOrTimedOut(EventLoopState& state,
                                                 bool should_stop,
                                                 bool cancel_flag) {
  if (state.in_flight.empty() ||
      (!should_stop && !cancel_flag && state.timed_in_flight_count == 0)) {
    return;
  }

  const auto now = (state.timed_in_flight_count > 0)
                       ? std::chrono::steady_clock::now()
                       : std::chrono::steady_clock::time_point{};
  for (auto it = state.in_flight.begin(); it != state.in_flight.end();) {
    CURL* easy = it->first;
    auto& entry = it->second;
    const bool already_canceled =
        entry->ctx->is_canceled.load(std::memory_order_acquire);
    const bool already_timed_out = (entry->ctx->timed_out_error_code != nullptr);

    // Do not newly trigger a phase timeout after cancellation or shutdown has
    // already been requested (native-layer.md §5.1).
    const bool timed_out =
        already_timed_out ||
        (!already_canceled && !should_stop && entry->has_timeout &&
         entry->ctx->CheckPhaseTimeout(now));

    if (already_canceled || should_stop || timed_out) {
      if (should_stop && !timed_out) {
        entry->ctx->is_canceled.store(true, std::memory_order_release);
      }
      auto owned_entry = std::move(entry);
      it = state.in_flight.erase(it);
      CompleteInFlightEntry(state, easy, std::move(owned_entry),
                            CURLE_ABORTED_BY_CALLBACK);
    } else {
      ++it;
    }
  }
}

// static
void CurlMultiTransport::HarvestCompletedTransfers(EventLoopState& state) {
  if (state.multi_handle == nullptr || state.in_flight.empty()) {
    return;
  }

  int still_running = 0;
  curl_multi_perform(state.multi_handle, &still_running);

  int msgs_left = 0;
  while (CURLMsg* msg = curl_multi_info_read(state.multi_handle, &msgs_left)) {
    if (msg->msg != CURLMSG_DONE) {
      continue;
    }
    CURL* easy = msg->easy_handle;
    CURLcode res = msg->data.result;
    auto it = state.in_flight.find(easy);
    if (it == state.in_flight.end()) {
      curl_multi_remove_handle(state.multi_handle, easy);
      ReleaseEasyHandle(state.easy_pool, easy, /*reusable=*/false);
      continue;
    }
    auto entry = std::move(it->second);
    state.in_flight.erase(it);
    CompleteInFlightEntry(state, easy, std::move(entry), res);
  }
}

bool CurlMultiTransport::EnsureEventLoopStartedLocked(
    std::string* out_error_message) {
  if (event_loop_started_) {
    return true;
  }
  try {
    event_loop_thread_ = std::thread(&CurlMultiTransport::RunEventLoop, this);
    event_loop_thread_id_ = event_loop_thread_.get_id();
    event_loop_started_ = true;
    return true;
  } catch (const std::exception& e) {
    if (out_error_message != nullptr) {
      *out_error_message =
          std::string("Failed to start libcurl event-loop thread: ") + e.what();
    }
    return false;
  } catch (...) {
    if (out_error_message != nullptr) {
      *out_error_message = "Failed to start libcurl event-loop thread.";
    }
    return false;
  }
}

void CurlMultiTransport::RunEventLoop() {
  struct LoopExitGuard {
    CurlMultiTransport* self;
    ~LoopExitGuard() {
      std::lock_guard<std::mutex> lock(self->mutex_);
      self->event_loop_exited_ = true;
      self->shutdown_cv_.notify_all();
    }
  } exit_guard{this};

  EventLoopState state;
  EasyPoolGuard easy_pool_guard{state.easy_pool};
  try {
    state.easy_pool.reserve(kMaxPooledEasyHandles);

    bool should_stop = false;

    while (true) {
      std::deque<PendingRequest> batch;
      if (has_pending_or_stop_.exchange(false, std::memory_order_acq_rel)) {
        std::lock_guard<std::mutex> lock(mutex_);
        batch.swap(pending_requests_);
        if (stop_requested_) {
          should_stop = true;
        }
      }

      // 1. Register newly queued requests onto the CURLM handle.
      RegisterPendingBatch(state, batch, should_stop);

      // Re-check stop_requested_ in case a configurator hook triggered reentrant
      // Shutdown().
      if (!should_stop &&
          has_pending_or_stop_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_requested_) {
          should_stop = true;
        }
      }

      // 2. Abort canceled, timed-out, or shutting-down transfers.
      const bool cancel_flag =
          cancel_requested_.exchange(false, std::memory_order_acq_rel);
      AbortInactiveOrTimedOut(state, should_stop, cancel_flag);
      FlushCallbacks(state);

      if (!should_stop &&
          has_pending_or_stop_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_requested_) {
          should_stop = true;
        }
      }

      if (should_stop && state.in_flight.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_requests_.empty()) {
          break;
        }
        has_pending_or_stop_.store(true, std::memory_order_release);
        continue;
      }

      // 3. Drive active transfers and harvest completed messages.
      HarvestCompletedTransfers(state);
      FlushCallbacks(state);

      // 4. Wait for network I/O, nearest phase deadline, or wakeup.
      if (has_pending_or_stop_.load(std::memory_order_acquire) ||
          cancel_requested_.load(std::memory_order_acquire)) {
        continue;
      }

      // When CURLM has not yet been acquired (e.g., only pre-canceled requests
      // arrived or an earlier AcquireMultiHandle failed transiently), wait on
      // idle_cv_ until new work or Shutdown() arrives so subsequent requests can
      // retry cleanly.
      if (state.multi_handle == nullptr) {
        std::unique_lock<std::mutex> lock(mutex_);
        idle_cv_.wait(lock, [&] {
          return stop_requested_ || !pending_requests_.empty();
        });
        has_pending_or_stop_.store(true, std::memory_order_release);
        continue;
      }

      const auto poll_now = (state.timed_in_flight_count > 0)
                                ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
      const int poll_timeout_ms = ComputePollTimeoutMs(state, poll_now);
      if (poll_timeout_ms == 0) {
        continue;
      }
      CURLMcode poll_res = curl_multi_poll(state.multi_handle, nullptr, 0,
                                           poll_timeout_ms, nullptr);
      if (poll_res != CURLM_OK) {
        // Avoid busy-spinning if curl_multi_poll fails unexpectedly.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }
  } catch (...) {
    // Top-level exception guard: never let an allocation or runtime exception
    // escape std::thread and trigger std::terminate(). Clean up all in-flight
    // handles and deliver remaining callbacks once before exiting.
    for (auto& [easy, entry] : state.in_flight) {
      if (entry != nullptr && entry->ctx != nullptr) {
        entry->ctx->easy_handle = nullptr;
      }
      if (state.multi_handle != nullptr) {
        curl_multi_remove_handle(state.multi_handle, easy);
      }
      ReleaseEasyHandle(state.easy_pool, easy, /*reusable=*/false);
      if (entry != nullptr && entry->on_complete) {
        try {
          const bool canceled =
              entry->ctx != nullptr &&
              entry->ctx->is_canceled.load(std::memory_order_acquire);
          entry->on_complete(
              canceled
                  ? MakeCancelResponse()
                  : MakeErrorResponse(TurboErrorCodes::kUnknown,
                                      "Event loop terminated unexpectedly."));
        } catch (...) {
        }
      }
    }
    state.in_flight.clear();
    FlushCallbacks(state);

    std::deque<PendingRequest> remaining;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_requested_ = true;
      remaining.swap(pending_requests_);
    }
    for (auto& pending : remaining) {
      if (pending.on_complete) {
        try {
          pending.on_complete(MakeErrorResponse(
              TurboErrorCodes::kUnknown,
              "Event loop terminated unexpectedly."));
        } catch (...) {
        }
      }
    }
  }
}

}  // namespace flutter_turbo_fetch
