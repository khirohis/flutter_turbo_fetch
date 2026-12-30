#ifndef FLUTTER_TURBO_FETCH_LINUX_TEST_LOOPBACK_HTTP_SERVER_H_
#define FLUTTER_TURBO_FETCH_LINUX_TEST_LOOPBACK_HTTP_SERVER_H_

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace flutter_turbo_fetch {
namespace test {

struct RecordedHttpRequest {
  std::string method;
  std::string target;
  std::map<std::string, std::string> headers;  // Last value per lowercase key.
  std::map<std::string, std::vector<std::string>> multi_headers;
  std::vector<std::pair<std::string, std::string>> raw_headers;
  std::string body;
};

// Minimal deterministic in-process HTTP/1.1 server bound to 127.0.0.1 on an
// OS-assigned ephemeral port for offline libcurl integration unit tests.
// Uses MSG_NOSIGNAL on all sends so abrupt client closes never trigger SIGPIPE.
class LoopbackHttpServer {
 public:
  using ResponseHandler =
      std::function<std::string(const RecordedHttpRequest&)>;
  using StreamingHandler =
      std::function<void(int client_fd, const RecordedHttpRequest&)>;

  explicit LoopbackHttpServer(ResponseHandler handler,
                              bool keep_alive = false)
      : LoopbackHttpServer(
            [h = std::move(handler)](int client_fd,
                                     const RecordedHttpRequest& req) {
              const std::string response = h(req);
              if (!response.empty()) {
                SendAll(client_fd, response);
              }
            },
            keep_alive) {}

  explicit LoopbackHttpServer(StreamingHandler handler,
                              bool keep_alive = false)
      : streaming_handler_(std::move(handler)), keep_alive_(keep_alive) {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      throw std::runtime_error("socket() failed.");
    }

    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (::bind(listen_fd_, reinterpret_cast<const sockaddr*>(&addr),
               sizeof(addr)) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      throw std::runtime_error("bind() failed.");
    }

    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr),
                      &addr_len) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      throw std::runtime_error("getsockname() failed.");
    }
    port_ = ntohs(addr.sin_port);

    if (::listen(listen_fd_, 16) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      throw std::runtime_error("listen() failed.");
    }

    server_thread_ = std::thread([this]() { ServeLoop(); });
  }

  ~LoopbackHttpServer() { Stop(); }

  LoopbackHttpServer(const LoopbackHttpServer&) = delete;
  LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;

  uint16_t port() const { return port_; }

  int accepted_connection_count() const {
    return accepted_connections_.load(std::memory_order_acquire);
  }

  std::string Url(const std::string& path = "/") const {
    return "http://127.0.0.1:" + std::to_string(port_) + path;
  }

  std::vector<RecordedHttpRequest> recorded_requests() const {
    std::lock_guard<std::mutex> lock(records_mutex_);
    return recorded_requests_;
  }

  static void SendAll(int client_fd, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
      const ssize_t n = ::send(client_fd, data.data() + sent,
                               data.size() - sent, MSG_NOSIGNAL);
      if (n <= 0) {
        break;
      }
      sent += static_cast<size_t>(n);
    }
  }

  void Stop() {
    if (stopped_.exchange(true)) {
      return;
    }
    // Only shutdown() the active client socket from Stop(); ServeLoop() owns
    // close() for both listen_fd_ and accepted client sockets so no thread ever
    // closes a file descriptor while another thread is in accept()/recv()/send().
    {
      std::lock_guard<std::mutex> lock(socket_mutex_);
      if (active_client_fd_ >= 0) {
        ::shutdown(active_client_fd_, SHUT_RDWR);
      }
    }
    WakeAcceptLoop();
    if (server_thread_.joinable()) {
      server_thread_.join();
    }
  }

 private:
  void WakeAcceptLoop() {
    int wake = ::socket(AF_INET, SOCK_STREAM, 0);
    if (wake < 0) {
      return;
    }
    timeval tv{};
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    ::setsockopt(wake, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(wake, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port_);
    (void)::connect(wake, reinterpret_cast<const sockaddr*>(&addr),
                    sizeof(addr));
    ::shutdown(wake, SHUT_RDWR);
    ::close(wake);
  }

  static std::string ToLowerAscii(std::string s) {
    for (char& ch : s) {
      unsigned char c = static_cast<unsigned char>(ch);
      if (c >= 'A' && c <= 'Z') {
        ch = static_cast<char>(c + ('a' - 'A'));
      }
    }
    return s;
  }

  static std::string TrimSpaces(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t')) {
      ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t')) {
      --end;
    }
    return s.substr(start, end - start);
  }

  static bool RecvRequest(int client_fd, RecordedHttpRequest* out_req) {
    timeval tv{};
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    ::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    std::string raw;
    char buf[4096];
    size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
      const ssize_t n = ::recv(client_fd, buf, sizeof(buf), 0);
      if (n <= 0) {
        return false;
      }
      raw.append(buf, static_cast<size_t>(n));
      header_end = raw.find("\r\n\r\n");
      if (raw.size() > 1024 * 1024) {
        return false;
      }
    }

    const std::string header_block = raw.substr(0, header_end);
    const size_t first_crlf = header_block.find("\r\n");
    const std::string request_line =
        (first_crlf == std::string::npos)
            ? header_block
            : header_block.substr(0, first_crlf);

    const size_t sp1 = request_line.find(' ');
    if (sp1 == std::string::npos) {
      return false;
    }
    const size_t sp2 = request_line.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) {
      return false;
    }

    RecordedHttpRequest req;
    req.method = request_line.substr(0, sp1);
    req.target = request_line.substr(sp1 + 1, sp2 - sp1 - 1);

    size_t content_length = 0;
    size_t pos = (first_crlf == std::string::npos) ? header_block.size()
                                                   : first_crlf + 2;
    while (pos < header_block.size()) {
      size_t line_end = header_block.find("\r\n", pos);
      if (line_end == std::string::npos) {
        line_end = header_block.size();
      }
      const std::string line = header_block.substr(pos, line_end - pos);
      pos = (line_end < header_block.size()) ? line_end + 2
                                             : header_block.size();
      const size_t colon = line.find(':');
      if (colon == std::string::npos) {
        continue;
      }
      const std::string raw_key = TrimSpaces(line.substr(0, colon));
      const std::string key = ToLowerAscii(raw_key);
      const std::string val = TrimSpaces(line.substr(colon + 1));
      req.raw_headers.emplace_back(raw_key, val);
      req.headers[key] = val;
      req.multi_headers[key].push_back(val);
      if (key == "content-length") {
        try {
          content_length = static_cast<size_t>(std::stoull(val));
        } catch (...) {
          content_length = 0;
        }
      }
    }

    std::string body = raw.substr(header_end + 4);
    while (body.size() < content_length) {
      const ssize_t n = ::recv(client_fd, buf, sizeof(buf), 0);
      if (n <= 0) {
        break;
      }
      body.append(buf, static_cast<size_t>(n));
    }
    if (body.size() > content_length) {
      body.resize(content_length);
    }
    req.body = std::move(body);

    *out_req = std::move(req);
    return true;
  }

  void ServeLoop() {
    while (!stopped_.load()) {
      if (listen_fd_ < 0) {
        break;
      }

      const int client_fd = ::accept(listen_fd_, nullptr, nullptr);
      if (client_fd < 0) {
        break;
      }
      {
        std::lock_guard<std::mutex> lock(socket_mutex_);
        if (stopped_.load()) {
          ::close(client_fd);
          break;
        }
        active_client_fd_ = client_fd;
      }
      accepted_connections_.fetch_add(1, std::memory_order_release);

      do {
        RecordedHttpRequest req;
        if (!RecvRequest(client_fd, &req)) {
          break;
        }
        {
          std::lock_guard<std::mutex> lock(records_mutex_);
          recorded_requests_.push_back(req);
        }
        streaming_handler_(client_fd, req);
      } while (keep_alive_ && !stopped_.load());

      {
        std::lock_guard<std::mutex> lock(socket_mutex_);
        active_client_fd_ = -1;
      }
      ::shutdown(client_fd, SHUT_RDWR);
      ::close(client_fd);
    }

    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
  }

  StreamingHandler streaming_handler_;
  bool keep_alive_ = false;
  mutable std::mutex socket_mutex_;
  int listen_fd_ = -1;
  int active_client_fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<int> accepted_connections_{0};
  std::atomic<bool> stopped_{false};
  std::thread server_thread_;
  mutable std::mutex records_mutex_;
  std::vector<RecordedHttpRequest> recorded_requests_;
};

}  // namespace test
}  // namespace flutter_turbo_fetch

#endif  // FLUTTER_TURBO_FETCH_LINUX_TEST_LOOPBACK_HTTP_SERVER_H_
