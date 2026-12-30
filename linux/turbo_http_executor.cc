#include "turbo_http_executor.h"

#include <algorithm>
#include <exception>
#include <utility>
#include <vector>

namespace flutter_turbo_fetch {

TurboHttpExecutor::TurboHttpExecutor(TurboSessionManager& session_manager)
    : transport_(session_manager) {}

TurboHttpExecutor::TurboHttpExecutor(TurboSessionManager& session_manager,
                                     TransportOverride transport_override)
    : transport_(session_manager),
      transport_override_(std::move(transport_override)) {}

TurboHttpExecutor::~TurboHttpExecutor() { Shutdown(); }

bool TurboHttpExecutor::IsOnEventLoopThread() const {
  return !transport_override_ && transport_.IsOnEventLoopThread();
}

bool TurboHttpExecutor::IsShutDown() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return is_shutdown_;
}

size_t TurboHttpExecutor::active_request_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return active_request_count_;
}

bool TurboHttpExecutor::has_active_request(
    const std::string& request_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = active_requests_.find(request_id);
  return it != active_requests_.end() && !it->second.empty();
}

void TurboHttpExecutor::UnregisterRequestLocked(
    const std::string& request_id,
    const std::shared_ptr<CurlRequestContext>& ctx) {
  auto it = active_requests_.find(request_id);
  if (it == active_requests_.end()) {
    return;
  }

  auto& entries = it->second;
  const size_t before = entries.size();
  entries.erase(std::remove(entries.begin(), entries.end(), ctx),
                entries.end());
  const size_t removed = before - entries.size();
  if (removed <= active_request_count_) {
    active_request_count_ -= removed;
  } else {
    active_request_count_ = 0;
  }
  if (entries.empty()) {
    active_requests_.erase(it);
  }
}

void TurboHttpExecutor::CancelRequest(const std::string& request_id) {
  if (request_id.empty()) {
    return;
  }

  std::vector<std::shared_ptr<CurlRequestContext>> to_cancel;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = active_requests_.find(request_id);
    if (it != active_requests_.end()) {
      to_cancel = it->second;
    }
  }

  if (!to_cancel.empty()) {
    for (auto& ctx : to_cancel) {
      if (ctx != nullptr) {
        ctx->is_canceled.store(true, std::memory_order_release);
      }
    }
    if (!transport_override_) {
      transport_.WakeupForCancel();
    }
  }
}

void TurboHttpExecutor::Shutdown() {
  std::unordered_map<std::string,
                     std::vector<std::shared_ptr<CurlRequestContext>>>
      to_cancel;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    is_shutdown_ = true;
    // O(1) allocation-free swap so Shutdown() / ~TurboHttpExecutor() cannot
    // fail with std::bad_alloc while draining active contexts.
    to_cancel.swap(active_requests_);
    active_request_count_ = 0;
  }

  for (auto& [id, entries] : to_cancel) {
    (void)id;
    for (auto& ctx : entries) {
      if (ctx != nullptr) {
        ctx->is_canceled.store(true, std::memory_order_release);
      }
    }
  }

  // Always delegate to transport_.Shutdown() so all concurrent external
  // Shutdown() callers wait for event-loop exit and teardown completion
  // (while reentrant calls on the event-loop thread return without self-join).
  if (!transport_override_) {
    transport_.Shutdown();
  }
}

void TurboHttpExecutor::Execute(
    const TurboHttpRequest& request,
    std::function<void(TurboHttpResponse)> on_result) {
  // 1. Shutdown check precedes pre-validation; invoke callback outside mutex_.
  if (IsShutDown()) {
    if (on_result) {
      on_result(MakeErrorResponse(TurboErrorCodes::kCancel,
                                  "Executor is shut down."));
    }
    return;
  }

  // 2. Synchronous pre-dispatch validation & normalization.
  ValidatedCurlRequest validated;
  std::string validation_error;
  bool valid = false;
  try {
    valid = ValidateCurlRequest(request, &validated, &validation_error);
  } catch (const std::exception& e) {
    if (on_result) {
      on_result(MakeErrorResponse(TurboErrorCodes::kUnknown, e.what()));
    }
    return;
  } catch (...) {
    if (on_result) {
      on_result(MakeErrorResponse(TurboErrorCodes::kUnknown,
                                  "Unexpected validation exception."));
    }
    return;
  }
  if (!valid) {
    if (on_result) {
      on_result(
          MakeErrorResponse(TurboErrorCodes::kConnectionError, validation_error));
    }
    return;
  }
  ExecuteValidated(std::move(validated), std::move(on_result));
}

void TurboHttpExecutor::Execute(
    TurboHttpRequest&& request,
    std::function<void(TurboHttpResponse)> on_result) {
  // 1. Shutdown check precedes pre-validation; invoke callback outside mutex_.
  if (IsShutDown()) {
    if (on_result) {
      on_result(MakeErrorResponse(TurboErrorCodes::kCancel,
                                  "Executor is shut down."));
    }
    return;
  }

  // 2. Synchronous pre-dispatch validation & normalization.
  ValidatedCurlRequest validated;
  std::string validation_error;
  bool valid = false;
  try {
    valid =
        ValidateCurlRequest(std::move(request), &validated, &validation_error);
  } catch (const std::exception& e) {
    if (on_result) {
      on_result(MakeErrorResponse(TurboErrorCodes::kUnknown, e.what()));
    }
    return;
  } catch (...) {
    if (on_result) {
      on_result(MakeErrorResponse(TurboErrorCodes::kUnknown,
                                  "Unexpected validation exception."));
    }
    return;
  }
  if (!valid) {
    if (on_result) {
      on_result(
          MakeErrorResponse(TurboErrorCodes::kConnectionError, validation_error));
    }
    return;
  }
  ExecuteValidated(std::move(validated), std::move(on_result));
}

void TurboHttpExecutor::ExecuteValidated(
    ValidatedCurlRequest&& validated,
    std::function<void(TurboHttpResponse)> on_result) {
  std::shared_ptr<CurlRequestContext> ctx;
  std::string request_id;
  try {
    ctx = std::make_shared<CurlRequestContext>();
    request_id = validated.request_id;
  } catch (const std::exception& e) {
    if (on_result) {
      on_result(MakeErrorResponse(TurboErrorCodes::kUnknown, e.what()));
    }
    return;
  } catch (...) {
    if (on_result) {
      on_result(MakeErrorResponse(TurboErrorCodes::kUnknown,
                                  "Failed to allocate request context."));
    }
    return;
  }
  ctx->on_result = std::move(on_result);

  auto complete_once = [this, request_id, ctx](TurboHttpResponse response) {
    if (!ctx->TryMarkCompleted()) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      UnregisterRequestLocked(request_id, ctx);
    }
    auto cb = std::move(ctx->on_result);
    if (cb) {
      cb(std::move(response));
    }
  };

  // Register synchronously and, for the real transport, enqueue atomically
  // under mutex_ so Shutdown() cannot complete transport shutdown while a new
  // request is still mid-submission.
  bool shut_down = false;
  bool start_failed = false;
  std::string start_error;
  bool should_wakeup = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (is_shutdown_) {
      shut_down = true;
    } else {
      bool registered = false;
      try {
        active_requests_[request_id].push_back(ctx);
        ++active_request_count_;
        registered = true;
        if (!transport_override_) {
          if (!transport_.Enqueue(std::move(validated), ctx,
                                  std::move(complete_once), &should_wakeup,
                                  &start_failed, &start_error)) {
            UnregisterRequestLocked(request_id, ctx);
            if (!start_failed) {
              shut_down = true;
            }
          }
        }
      } catch (const std::exception& e) {
        if (registered) {
          UnregisterRequestLocked(request_id, ctx);
        }
        start_failed = true;
        start_error = e.what();
      } catch (...) {
        if (registered) {
          UnregisterRequestLocked(request_id, ctx);
        }
        start_failed = true;
        start_error = "Failed to register request.";
      }
    }
  }

  if (shut_down) {
    auto cb = std::move(ctx->on_result);
    if (cb) {
      cb(MakeErrorResponse(TurboErrorCodes::kCancel, "Executor is shut down."));
    }
    return;
  }

  if (start_failed) {
    auto cb = std::move(ctx->on_result);
    if (cb) {
      cb(MakeErrorResponse(
          TurboErrorCodes::kUnknown,
          start_error.empty() ? "Failed to start libcurl event-loop thread."
                              : start_error));
    }
    return;
  }

  if (!transport_override_) {
    if (should_wakeup) {
      transport_.Wakeup();
    }
    return;
  }

  auto fail_transport_override = [&](std::string_view message) {
    if (ctx->TryMarkCompleted()) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        UnregisterRequestLocked(request_id, ctx);
      }
      auto cb = std::move(ctx->on_result);
      if (cb) {
        cb(MakeErrorResponse(TurboErrorCodes::kUnknown, message));
      }
    }
  };

  try {
    transport_override_(std::move(validated), ctx, std::move(complete_once));
  } catch (const std::exception& e) {
    fail_transport_override(e.what());
  } catch (...) {
    fail_transport_override("Unexpected native runtime exception.");
  }
}

}  // namespace flutter_turbo_fetch
