#include "mobile_usb_relay.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace crossdesk::harmony {
namespace {
constexpr size_t kMaxFrame = 65536;
constexpr size_t kBatchBytes = 512 * 1024;
constexpr size_t kReadBytes = 256 * 1024;

struct Counters {
  std::atomic<uint64_t> udp_in{0};
  std::atomic<uint64_t> udp_out{0};
  std::atomic<uint64_t> tcp_in{0};
  std::atomic<uint64_t> tcp_out{0};
  std::atomic<uint64_t> bytes_in{0};
  std::atomic<uint64_t> bytes_out{0};
  std::atomic<uint64_t> drops{0};
  std::atomic<bool> connected{false};
};

class UsbRelay {
 public:
  ~UsbRelay() { Stop(); }

  bool Start(uint16_t tcp_port, uint16_t viewer_port, uint16_t host_port) {
    if (running_.load()) return false;
    viewer_port_ = viewer_port;
    viewer_address_ = {};
    viewer_address_.sin_family = AF_INET;
    viewer_address_.sin_port = htons(viewer_port);
    viewer_address_.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    tcp_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (tcp_fd_ < 0) return false;
    int one = 1;
    setsockopt(tcp_fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int send_buffer = 4 * 1024 * 1024;
    setsockopt(tcp_fd_, SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer));
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(tcp_port);
    target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(tcp_fd_, reinterpret_cast<sockaddr*>(&target),
                sizeof(target)) != 0) {
      CloseAll();
      return false;
    }

    udp_fd_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_fd_ < 0) {
      CloseAll();
      return false;
    }
    int buffer = 4 * 1024 * 1024;
    setsockopt(udp_fd_, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(host_port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(udp_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) !=
        0) {
      CloseAll();
      return false;
    }
    client_fd_.store(tcp_fd_);
    counters_.connected.store(true);
    running_.store(true);
    thread_ = std::thread([this, client = tcp_fd_] { Serve(client); });
    return true;
  }

  void Stop() {
    if (!running_.exchange(false)) {
      CloseAll();
      return;
    }
    const int client = client_fd_.load();
    if (client >= 0) shutdown(client, SHUT_RDWR);
    if (thread_.joinable()) thread_.join();
    CloseAll();
  }

  std::string Stats() const {
    std::ostringstream text;
    text << "{\"connected\":" << (counters_.connected.load() ? "true" : "false")
         << ",\"udpIn\":" << counters_.udp_in.load()
         << ",\"udpOut\":" << counters_.udp_out.load()
         << ",\"tcpIn\":" << counters_.tcp_in.load()
         << ",\"tcpOut\":" << counters_.tcp_out.load()
         << ",\"bytesIn\":" << counters_.bytes_in.load()
         << ",\"bytesOut\":" << counters_.bytes_out.load()
         << ",\"drops\":" << counters_.drops.load() << "}";
    return text.str();
  }

 private:
  void CloseAll() {
    if (client_fd_.load() >= 0) {
      close(client_fd_.load());
      client_fd_.store(-1);
      tcp_fd_ = -1;
    } else if (tcp_fd_ >= 0) {
      close(tcp_fd_);
      tcp_fd_ = -1;
    }
    if (udp_fd_ >= 0) {
      close(udp_fd_);
      udp_fd_ = -1;
    }
    counters_.connected.store(false);
  }

  void Serve(int client) {
    std::vector<uint8_t> pending;
    std::vector<uint8_t> incoming;
    size_t pending_offset = 0;
    while (running_.load()) {
      pollfd fds[2] = {{client, POLLIN, 0}, {udp_fd_, POLLIN, 0}};
      if (pending_offset < pending.size()) fds[0].events |= POLLOUT;
      const int ready = poll(fds, 2, 50);
      if (!running_.load()) return;
      if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) return;

      if (fds[1].revents & POLLIN) {
        uint8_t datagram[kMaxFrame];
        for (int burst = 0; burst < 128; ++burst) {
          const ssize_t size =
              recvfrom(udp_fd_, datagram, sizeof(datagram), MSG_DONTWAIT,
                       nullptr, nullptr);
          if (size <= 0) break;
          const size_t old = pending.size();
          pending.resize(old + 4 + static_cast<size_t>(size));
          const uint32_t length = static_cast<uint32_t>(size);
          pending[old] = static_cast<uint8_t>((length >> 24) & 0xff);
          pending[old + 1] = static_cast<uint8_t>((length >> 16) & 0xff);
          pending[old + 2] = static_cast<uint8_t>((length >> 8) & 0xff);
          pending[old + 3] = static_cast<uint8_t>(length & 0xff);
          std::memcpy(pending.data() + old + 4, datagram,
                      static_cast<size_t>(size));
          counters_.udp_in.fetch_add(1, std::memory_order_relaxed);
          counters_.bytes_in.fetch_add(static_cast<uint64_t>(size),
                                       std::memory_order_relaxed);
          if (pending.size() - pending_offset >= kBatchBytes) break;
        }
      }

      if (fds[0].revents & POLLOUT && pending_offset < pending.size()) {
        const ssize_t written =
            send(client, pending.data() + pending_offset,
                 pending.size() - pending_offset,
                 MSG_NOSIGNAL | MSG_DONTWAIT);
        if (written > 0) {
          pending_offset += static_cast<size_t>(written);
          counters_.tcp_out.fetch_add(static_cast<uint64_t>(written),
                                      std::memory_order_relaxed);
          if (pending_offset == pending.size()) {
            pending.clear();
            pending_offset = 0;
          } else if (pending_offset > kReadBytes) {
            pending.erase(pending.begin(), pending.begin() + pending_offset);
            pending_offset = 0;
          }
        } else if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
          return;
        }
      }

      if (fds[0].revents & POLLIN) {
        uint8_t buffer[kReadBytes];
        const ssize_t size = recv(client, buffer, sizeof(buffer), 0);
        if (size <= 0) return;
        counters_.tcp_in.fetch_add(static_cast<uint64_t>(size),
                                   std::memory_order_relaxed);
        incoming.insert(incoming.end(), buffer, buffer + size);
        size_t offset = 0;
        while (incoming.size() - offset >= 4) {
          const uint32_t length =
              (static_cast<uint32_t>(incoming[offset]) << 24) |
              (static_cast<uint32_t>(incoming[offset + 1]) << 16) |
              (static_cast<uint32_t>(incoming[offset + 2]) << 8) |
              static_cast<uint32_t>(incoming[offset + 3]);
          if (length == 0 || length > kMaxFrame) {
            counters_.drops.fetch_add(1, std::memory_order_relaxed);
            return;
          }
          if (incoming.size() - offset < 4 + length) break;
          const ssize_t written = sendto(
              udp_fd_, incoming.data() + offset + 4, length, MSG_DONTWAIT,
              reinterpret_cast<const sockaddr*>(&viewer_address_),
              sizeof(viewer_address_));
          if (written > 0) {
            counters_.udp_out.fetch_add(1, std::memory_order_relaxed);
            counters_.bytes_out.fetch_add(static_cast<uint64_t>(written),
                                          std::memory_order_relaxed);
          } else {
            counters_.drops.fetch_add(1, std::memory_order_relaxed);
          }
          offset += 4 + length;
        }
        if (offset) incoming.erase(incoming.begin(), incoming.begin() + offset);
      }
    }
  }

  std::atomic<bool> running_{false};
  std::atomic<int> client_fd_{-1};
  int tcp_fd_ = -1;
  int udp_fd_ = -1;
  uint16_t viewer_port_ = 0;
  sockaddr_in viewer_address_{};
  Counters counters_;
  std::thread thread_;
};

std::mutex relay_mutex;
std::unique_ptr<UsbRelay> relay;
}

bool MobileStartUsbRelay(uint32_t tcp_port, uint32_t viewer_udp_port,
                         uint32_t host_udp_port) {
  if (!tcp_port || !viewer_udp_port || !host_udp_port) return false;
  std::lock_guard lock(relay_mutex);
  if (relay) relay->Stop();
  relay = std::make_unique<UsbRelay>();
  if (!relay->Start(static_cast<uint16_t>(tcp_port),
                    static_cast<uint16_t>(viewer_udp_port),
                    static_cast<uint16_t>(host_udp_port))) {
    relay.reset();
    return false;
  }
  return true;
}

void MobileStopUsbRelay() {
  std::lock_guard lock(relay_mutex);
  if (relay) relay->Stop();
  relay.reset();
}

std::string MobileUsbRelayStats() {
  std::lock_guard lock(relay_mutex);
  return relay ? relay->Stats() : std::string("{}");
}
}
