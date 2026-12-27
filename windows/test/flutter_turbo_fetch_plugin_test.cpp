#include "flutter_turbo_fetch_plugin.h"

#include <flutter/binary_messenger.h>

#include <map>
#include <memory>
#include <optional>
#include <string>

#include "test/test_assertions.h"
#include "turbo_http_executor.h"

namespace flutter_turbo_fetch {
namespace test {

namespace {

class FakeBinaryMessenger : public flutter::BinaryMessenger {
 public:
  explicit FakeBinaryMessenger(std::vector<std::string>* events = nullptr)
      : events_(events) {}

  void Send(const std::string& /*channel*/,
            const uint8_t* /*message*/,
            size_t /*message_size*/,
            flutter::BinaryReply /*reply*/ = nullptr) const override {}

  void SetMessageHandler(const std::string& channel,
                         flutter::BinaryMessageHandler handler) override {
    if (handler) {
      active_handlers_[channel] = std::move(handler);
    } else {
      active_handlers_.erase(channel);
      cleared_channels_[channel] += 1;
      if (events_ != nullptr) {
        events_->push_back("unregister:" + channel);
      }
    }
  }

  size_t active_handler_count() const { return active_handlers_.size(); }
  int cleared_count(const std::string& channel) const {
    auto it = cleared_channels_.find(channel);
    return it != cleared_channels_.end() ? it->second : 0;
  }

 private:
  std::vector<std::string>* events_ = nullptr;
  std::map<std::string, flutter::BinaryMessageHandler> active_handlers_;
  std::map<std::string, int> cleared_channels_;
};

class FakeTurboHttpExecutor : public TurboHttpExecutor {
 public:
  explicit FakeTurboHttpExecutor(int* external_shutdown_calls = nullptr,
                                 std::vector<std::string>* events = nullptr)
      : external_shutdown_calls_(external_shutdown_calls), events_(events) {}

  void Execute(const TurboHttpRequest& request,
               std::function<void(TurboHttpResponse)> on_result) override {
    captured_request_id = request.request_id();
    captured_on_result = std::move(on_result);
  }

  void Cancel(const std::string& request_id) override {
    canceled_request_id = request_id;
  }

  void Shutdown() override {
    ++shutdown_calls;
    if (external_shutdown_calls_ != nullptr) {
      ++(*external_shutdown_calls_);
    }
    if (events_ != nullptr) {
      events_->push_back("shutdown");
    }
  }

  std::string captured_request_id;
  std::function<void(TurboHttpResponse)> captured_on_result;
  std::string canceled_request_id;
  int shutdown_calls = 0;

 private:
  int* external_shutdown_calls_ = nullptr;
  std::vector<std::string>* events_ = nullptr;
};

}  // namespace

TURBO_TEST(FlutterTurboFetchPlugin_DestructorUnregistersHostApiAndShutsDown) {
  std::vector<std::string> events;
  int shutdown_calls = 0;
  FakeBinaryMessenger messenger(&events);

  {
    auto fake_executor =
        std::make_unique<FakeTurboHttpExecutor>(&shutdown_calls, &events);
    FlutterTurboFetchPlugin plugin(std::move(fake_executor), &messenger);
    TurboFetchHostApi::SetUp(&messenger, &plugin);
    ASSERT_EQ(static_cast<size_t>(2), messenger.active_handler_count());
    ASSERT_EQ(0, shutdown_calls);
  }

  ASSERT_EQ(static_cast<size_t>(0), messenger.active_handler_count());
  ASSERT_EQ(1, shutdown_calls);
  ASSERT_EQ(
      1, messenger.cleared_count(
             "dev.flutter.pigeon.flutter_turbo_fetch.TurboFetchHostApi."
             "executeRequest"));
  ASSERT_EQ(
      1, messenger.cleared_count(
             "dev.flutter.pigeon.flutter_turbo_fetch.TurboFetchHostApi."
             "cancelRequest"));
  // Host API channels must be unregistered before executor Shutdown() runs.
  ASSERT_EQ(static_cast<size_t>(3), events.size());
  ASSERT_EQ(std::string("shutdown"), events.back());
  ASSERT_TRUE(events[0].rfind("unregister:", 0) == 0);
  ASSERT_TRUE(events[1].rfind("unregister:", 0) == 0);
}

TURBO_TEST(FlutterTurboFetchPlugin_ExecuteAndCancelDelegateToExecutor) {
  auto fake_executor = std::make_unique<FakeTurboHttpExecutor>();
  FakeTurboHttpExecutor* raw_fake = fake_executor.get();

  FlutterTurboFetchPlugin plugin(std::move(fake_executor));

  const int64_t timeout_ms = 5000;
  TurboHttpRequest request("req-cancel-test", "https://example.com/data", "GET",
                           flutter::EncodableMap{}, nullptr, &timeout_ms,
                           &timeout_ms, &timeout_ms, true, false, nullptr);

  std::optional<TurboHttpResponse> received_response;
  plugin.ExecuteRequest(request, [&](ErrorOr<TurboHttpResponse> reply) {
    ASSERT_FALSE(reply.has_error());
    received_response = reply.value();
  });

  ASSERT_EQ(std::string("req-cancel-test"), raw_fake->captured_request_id);
  ASSERT_FALSE(received_response.has_value());

  std::optional<FlutterError> cancel_error =
      plugin.CancelRequest("req-cancel-test");
  ASSERT_FALSE(cancel_error.has_value());
  ASSERT_EQ(std::string("req-cancel-test"), raw_fake->canceled_request_id);

  TurboHttpResponse expected_res;
  expected_res.set_error_code("cancel");
  expected_res.set_error_message("Canceled");
  raw_fake->captured_on_result(expected_res);

  ASSERT_TRUE(received_response.has_value());
  ASSERT_NE(nullptr, received_response->error_code());
  ASSERT_EQ(std::string("cancel"), *received_response->error_code());
}

}  // namespace test
}  // namespace flutter_turbo_fetch

int main() { return ::flutter_turbo_fetch::test::RunAllTests(); }

