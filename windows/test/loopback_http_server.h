#ifndef FLUTTER_TURBO_FETCH_WINDOWS_TEST_LOOPBACK_HTTP_SERVER_H_
#define FLUTTER_TURBO_FETCH_WINDOWS_TEST_LOOPBACK_HTTP_SERVER_H_

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace flutter_turbo_fetch {
namespace test {

struct RecordedHttpRequest {
  std::string method;
  std::string target;
  std::map<std::string, std::string> headers;  // Last value per lowercase key.
  std::map<std::string, std::vector<std::string>> multi_headers;
  std::string body;
};

// Minimal deterministic in-process HTTP/1.1 server bound to 127.0.0.1 on an
// OS-assigned ephemeral port for offline WinHTTP integration unit tests.
class LoopbackHttpServer {
 public:
  using Handler = std::function<std::string(const RecordedHttpRequest&)>;

  explicit LoopbackHttpServer(Handler handler) : handler_(std::move(handler)) {
    static const bool wsa_ok = []() {
      WSADATA wsa_data{};
      return WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0;
    }();
    if (!wsa_ok) {
      throw std::runtime_error("WSAStartup failed.");
    }

    listen_socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_socket_ == INVALID_SOCKET) {
      throw std::runtime_error("socket() failed.");
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(listen_socket_, reinterpret_cast<const sockaddr*>(&addr),
             sizeof(addr)) == SOCKET_ERROR) {
      closesocket(listen_socket_);
      listen_socket_ = INVALID_SOCKET;
      throw std::runtime_error("bind() failed.");
    }

    int addr_len = sizeof(addr);
    if (getsockname(listen_socket_, reinterpret_cast<sockaddr*>(&addr),
                    &addr_len) == SOCKET_ERROR) {
      closesocket(listen_socket_);
      listen_socket_ = INVALID_SOCKET;
      throw std::runtime_error("getsockname() failed.");
    }
    port_ = ntohs(addr.sin_port);

    if (listen(listen_socket_, SOMAXCONN) == SOCKET_ERROR) {
      closesocket(listen_socket_);
      listen_socket_ = INVALID_SOCKET;
      throw std::runtime_error("listen() failed.");
    }

    server_thread_ = std::thread([this]() { ServeLoop(); });
  }

  ~LoopbackHttpServer() { Stop(); }

  LoopbackHttpServer(const LoopbackHttpServer&) = delete;
  LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;

  uint16_t port() const { return port_; }

  std::string Url(const std::string& path = "/") const {
    return "http://127.0.0.1:" + std::to_string(port_) + path;
  }

  std::vector<RecordedHttpRequest> recorded_requests() const {
    std::lock_guard<std::mutex> lock(records_mutex_);
    return recorded_requests_;
  }

  void Stop() {
    if (stopped_.exchange(true)) {
      return;
    }
    // Only shutdown() the active client socket from Stop(); ServeLoop() owns
    // closesocket() for both listen_socket_ and accepted client sockets so no
    // thread ever closes a socket handle while another thread is in
    // accept()/recv()/send() (prevents STATUS_INVALID_HANDLE under strict
    // handle checks).
    {
      std::lock_guard<std::mutex> lock(socket_mutex_);
      if (active_client_ != INVALID_SOCKET) {
        shutdown(active_client_, SD_BOTH);
      }
    }
    WakeAcceptLoop();
    if (server_thread_.joinable()) {
      server_thread_.join();
    }
  }

 private:
  void WakeAcceptLoop() {
    SOCKET wake = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (wake == INVALID_SOCKET) {
      return;
    }
    DWORD timeout_ms = 1000;
    setsockopt(wake, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
    setsockopt(wake, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port_);
    connect(wake, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    shutdown(wake, SD_BOTH);
    closesocket(wake);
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

  static bool RecvRequest(SOCKET client, RecordedHttpRequest* out_req) {
    DWORD timeout_ms = 5000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

    std::string raw;
    char buf[4096];
    size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
      int n = recv(client, buf, sizeof(buf), 0);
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
    size_t first_crlf = header_block.find("\r\n");
    const std::string request_line =
        (first_crlf == std::string::npos)
            ? header_block
            : header_block.substr(0, first_crlf);

    size_t sp1 = request_line.find(' ');
    if (sp1 == std::string::npos) {
      return false;
    }
    size_t sp2 = request_line.find(' ', sp1 + 1);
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
      size_t colon = line.find(':');
      if (colon == std::string::npos) {
        continue;
      }
      const std::string key = ToLowerAscii(TrimSpaces(line.substr(0, colon)));
      const std::string val = TrimSpaces(line.substr(colon + 1));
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
      int n = recv(client, buf, sizeof(buf), 0);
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

  static void SendAll(SOCKET client, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
      int n = send(client, data.data() + sent,
                   static_cast<int>(data.size() - sent), 0);
      if (n <= 0) {
        break;
      }
      sent += static_cast<size_t>(n);
    }
  }

  void ServeLoop() {
    while (!stopped_.load()) {
      if (listen_socket_ == INVALID_SOCKET) {
        break;
      }

      SOCKET client = accept(listen_socket_, nullptr, nullptr);
      if (client == INVALID_SOCKET) {
        break;
      }
      {
        std::lock_guard<std::mutex> lock(socket_mutex_);
        if (stopped_.load()) {
          closesocket(client);
          break;
        }
        active_client_ = client;
      }

      RecordedHttpRequest req;
      if (RecvRequest(client, &req)) {
        {
          std::lock_guard<std::mutex> lock(records_mutex_);
          recorded_requests_.push_back(req);
        }
        const std::string response = handler_(req);
        if (!response.empty()) {
          SendAll(client, response);
        }
      }

      {
        std::lock_guard<std::mutex> lock(socket_mutex_);
        active_client_ = INVALID_SOCKET;
      }
      shutdown(client, SD_BOTH);
      closesocket(client);
    }

    if (listen_socket_ != INVALID_SOCKET) {
      closesocket(listen_socket_);
      listen_socket_ = INVALID_SOCKET;
    }
  }

  Handler handler_;
  mutable std::mutex socket_mutex_;
  SOCKET listen_socket_ = INVALID_SOCKET;
  SOCKET active_client_ = INVALID_SOCKET;
  uint16_t port_ = 0;
  std::atomic<bool> stopped_{false};
  std::thread server_thread_;
  mutable std::mutex records_mutex_;
  std::vector<RecordedHttpRequest> recorded_requests_;
};

}  // namespace test
}  // namespace flutter_turbo_fetch

#endif  // FLUTTER_TURBO_FETCH_WINDOWS_TEST_LOOPBACK_HTTP_SERVER_H_
