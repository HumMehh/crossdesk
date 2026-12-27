#include "usb_direct_host.h"

#include "rd_log.h"

#ifndef _WIN32

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <vector>

namespace crossdesk::lan {
namespace {

bool UsbDiagEnabled() {
  static const bool enabled = std::getenv("CROSSDESK_DIAG") != nullptr;
  return enabled;
}
constexpr uint16_t kSignalDevicePort = 52888;
constexpr uint16_t kSignalProxyPort = 52889;
constexpr uint16_t kViewerUdpPort = 48610;
constexpr uint16_t kHostUdpPort = 48611;
constexpr uint16_t kTunnelPort = 48612;

std::string Run(const std::string& command) {
  FILE* pipe = popen(command.c_str(), "r");
  if (!pipe) return {};
  std::string output;
  char buffer[512];
  while (fgets(buffer, sizeof(buffer), pipe)) output += buffer;
  pclose(pipe);
  return output;
}

std::string HdcPath() {
  if (const char* configured = std::getenv("CROSSDESK_HDC");
      configured && *configured)
    return configured;
  const char* candidates[] = {
      "/Applications/DevEco-Studio.app/Contents/sdk/default/openharmony/"
      "toolchains/hdc",
      "/Applications/DevEco-Studio.app/Contents/sdk/default/hms/toolchains/hdc",
  };
  for (const char* candidate : candidates)
    if (access(candidate, X_OK) == 0) return candidate;
  return "hdc";
}

std::string Quote(const std::string& value) { return "'" + value + "'"; }

std::string Trim(std::string value) {
  const auto first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return {};
  const auto last = value.find_last_not_of(" \t\r\n");
  return value.substr(first, last - first + 1);
}

bool ForwardPresent(const std::string& hdc, const std::string& serial,
                    uint16_t device, uint16_t host) {
  const auto output =
      Run(Quote(hdc) + " -t " + Quote(serial) + " fport ls");
  const auto needle = "tcp:" + std::to_string(device) + " tcp:" +
                      std::to_string(host);
  return output.find(needle) != std::string::npos;
}

bool EnsureForward(const std::string& hdc, const std::string& serial,
                   uint16_t device, uint16_t host) {
  if (ForwardPresent(hdc, serial, device, host)) return true;
  const auto output = Run(Quote(hdc) + " -t " + Quote(serial) + " rport tcp:" +
                          std::to_string(device) + " tcp:" +
                          std::to_string(host));
  return output.find("OK") != std::string::npos ||
         output.find("already") != std::string::npos;
}

void RemoveForward(const std::string& hdc, const std::string& serial,
                   uint16_t device, uint16_t host) {
  if (!ForwardPresent(hdc, serial, device, host)) return;
  Run(Quote(hdc) + " -t " + Quote(serial) + " fport rm tcp:" +
      std::to_string(device) + " tcp:" + std::to_string(host));
}

bool SendAll(int socket, const void* data, size_t size) {
  const char* bytes = static_cast<const char*>(data);
  while (size) {
    const ssize_t written = send(socket, bytes, size, 0);
    if (written <= 0) return false;
    bytes += written;
    size -= static_cast<size_t>(written);
  }
  return true;
}

void ConfigureTcpLowLatency(int fd) {
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  int buffer = 1024 * 1024;
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
}

int ListenLoopback(uint16_t port, int backlog) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int reuse = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
      listen(fd, backlog) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

sockaddr_in Endpoint(const std::string& address, uint16_t port) {
  sockaddr_in endpoint{};
  endpoint.sin_family = AF_INET;
  endpoint.sin_port = htons(port);
  inet_pton(AF_INET, address.c_str(), &endpoint.sin_addr);
  return endpoint;
}

// hdc forwards the tablet's loopback connection to this proxy. Dialing the
// desktop through its own LAN address keeps the direct channel inside the
// authenticated same-LAN policy.
void ProxyConnection(int client, const std::string& address,
                     const std::atomic<bool>& stopping) {
  ConfigureTcpLowLatency(client);
  const int backend = socket(AF_INET, SOCK_STREAM, 0);
  if (backend < 0) {
    close(client);
    return;
  }
  ConfigureTcpLowLatency(backend);
  sockaddr_in source{};
  source.sin_family = AF_INET;
  source.sin_port = 0;
  inet_pton(AF_INET, address.c_str(), &source.sin_addr);
  const auto target = Endpoint(address, kSignalDevicePort);
  if (bind(backend, reinterpret_cast<sockaddr*>(&source), sizeof(source)) != 0 ||
      connect(backend, reinterpret_cast<const sockaddr*>(&target),
              sizeof(target)) != 0) {
    close(backend);
    close(client);
    return;
  }
  pollfd fds[2] = {{client, POLLIN, 0}, {backend, POLLIN, 0}};
  std::vector<char> buffer(256 * 1024);
  while (!stopping.load()) {
    const int ready = poll(fds, 2, 500);
    if (ready <= 0) continue;
    for (int index = 0; index < 2; ++index) {
      if (!(fds[index].revents & (POLLIN | POLLHUP | POLLERR))) continue;
      const ssize_t size = recv(fds[index].fd, buffer.data(), buffer.size(), 0);
      if (size <= 0) {
        close(client);
        close(backend);
        return;
      }
      if (!SendAll(fds[index ^ 1].fd, buffer.data(),
                   static_cast<size_t>(size))) {
        close(client);
        close(backend);
        return;
      }
    }
  }
  close(client);
  close(backend);
}
}  // namespace

UsbDirectHost::UsbDirectHost(AddressProvider address)
    : address_provider_(std::move(address)) {}

UsbDirectHost::~UsbDirectHost() { Stop(); }

void UsbDirectHost::Start() {
  if (worker_.joinable()) return;
  stop_ = false;
  worker_ = std::thread([this] { Worker(); });
}

void UsbDirectHost::Stop() {
  stop_ = true;
  if (worker_.joinable()) worker_.join();
  StopTunnel();
}

std::string UsbDirectHost::FindSerial() const {
  const auto output = Run(Quote(HdcPath()) + " list targets");
  std::istringstream lines(output);
  std::string line;
  while (std::getline(lines, line)) {
    line = Trim(line);
    if (line.empty() || line.front() == '[') continue;
    // Emulator / network targets use host:port; the USB tunnel needs a
    // physical serial so hdc reverse forwards are device-local.
    if (line.find(':') != std::string::npos) continue;
    return line.substr(0, line.find_first_of(" \t"));
  }
  return {};
}

void UsbDirectHost::Worker() {
  const std::string hdc = HdcPath();
  while (!stop_.load()) {
    const auto serial = FindSerial();
    if (serial.empty()) {
      if (tunnel_.load()) StopTunnel();
      usb_mode_ = false;
    } else if (!tunnel_.load() || serial != serial_) {
      if (tunnel_.load()) StopTunnel();
      const auto address = address_provider_();
      const bool started = !address.empty() && StartTunnel(serial, address);
      if (UsbDiagEnabled())
        LOG_INFO("USB tunnel {} serial={} address={}",
                 started ? "started" : "failed", serial, address);
      usb_mode_ = started;
    } else {
      // hdc can drop reverse forwards (hdc restart, cable re-plug, login
      // ordering). Nothing else re-created them once the tunnel was up, so the
      // tablet showed "USB direct unavailable" until the app was restarted.
      const bool forwards = EnsureForward(hdc, serial, kSignalDevicePort, kSignalProxyPort) &&
                            EnsureForward(hdc, serial, kTunnelPort, kTunnelPort);
      if (!forwards) {
        if (UsbDiagEnabled()) LOG_WARN("USB forwards lost, rebuilding tunnel");
        StopTunnel();
        usb_mode_ = false;
      } else {
        usb_mode_ = tunnel_.load();
      }
    }
    for (int tick = 0; tick < 20 && !stop_.load(); ++tick)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  StopTunnel();
}

bool UsbDirectHost::StartTunnel(const std::string& serial,
                                const std::string& address) {
  const std::string hdc = HdcPath();
  proxy_listen_ = ListenLoopback(kSignalProxyPort, 4);
  relay_listen_ = ListenLoopback(kTunnelPort, 1);
  relay_udp_ = socket(AF_INET, SOCK_DGRAM, 0);
  int buffer = 4 * 1024 * 1024;
  if (relay_udp_ >= 0) {
    setsockopt(relay_udp_, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
    setsockopt(relay_udp_, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
    const auto udp = Endpoint(address, kViewerUdpPort);
    if (bind(relay_udp_, reinterpret_cast<const sockaddr*>(&udp),
             sizeof(udp)) != 0) {
      close(relay_udp_);
      relay_udp_ = -1;
    }
  }
  if (proxy_listen_ < 0 || relay_listen_ < 0 || relay_udp_ < 0) {
    LOG_WARN("USB tunnel sockets failed: proxy={} relay={} udp={} address={}",
             proxy_listen_, relay_listen_, relay_udp_, address);
    StopTunnel();
    return false;
  }
  if (UsbDiagEnabled())
    LOG_INFO("USB tunnel sockets ready: address={} proxy_port={} relay_port={} udp_port={}",
             address, kSignalProxyPort, kTunnelPort, kViewerUdpPort);

  proxy_stop_ = false;
  proxy_thread_ = std::thread([this, address] {
    while (!proxy_stop_.load()) {
      pollfd listener{proxy_listen_, POLLIN, 0};
      if (poll(&listener, 1, 500) <= 0) continue;
      const int client = accept(proxy_listen_, nullptr, nullptr);
      if (client < 0) continue;
      proxy_clients_.emplace_back([this, client, address] {
        ProxyConnection(client, address, proxy_stop_);
      });
    }
  });

  relay_stop_ = false;
  relay_thread_ = std::thread([this, address] {
    int client = -1;
    std::vector<uint8_t> pending;
    pending.reserve(64 * 1024);
    const auto host = Endpoint(address, kHostUdpPort);
    std::vector<uint8_t> datagram(65536);
    std::vector<char> received(256 * 1024);
    while (!relay_stop_.load()) {
      pollfd fds[3] = {{relay_listen_, POLLIN, 0},
                       {relay_udp_, POLLIN, 0},
                       {client, POLLIN, 0}};
      const int count = client >= 0 ? 3 : 2;
      if (poll(fds, count, 500) <= 0) continue;
      if (fds[0].revents & POLLIN) {
        const int accepted = accept(relay_listen_, nullptr, nullptr);
        if (accepted >= 0) {
          ConfigureTcpLowLatency(accepted);
          if (client >= 0) close(client);
          client = accepted;
          pending.clear();
        }
      }
      if (client >= 0 && (fds[2].revents & (POLLIN | POLLHUP | POLLERR))) {
        const ssize_t size = recv(client, received.data(), received.size(), 0);
        if (size <= 0) {
          close(client);
          client = -1;
          pending.clear();
        } else {
          pending.insert(pending.end(), received.begin(),
                         received.begin() + size);
        }
      }
      while (client >= 0 && pending.size() >= 4) {
        const uint32_t length = (static_cast<uint32_t>(pending[0]) << 24) |
                                (static_cast<uint32_t>(pending[1]) << 16) |
                                (static_cast<uint32_t>(pending[2]) << 8) |
                                static_cast<uint32_t>(pending[3]);
        if (length == 0 || length > 65536) {
          close(client);
          client = -1;
          pending.clear();
          break;
        }
        if (pending.size() < 4 + length) break;
        sendto(relay_udp_, pending.data() + 4, length, 0,
               reinterpret_cast<const sockaddr*>(&host), sizeof(host));
        pending.erase(pending.begin(), pending.begin() + 4 + length);
      }
      if (fds[1].revents & POLLIN) {
        const ssize_t size = recv(relay_udp_, datagram.data(), datagram.size(), 0);
        if (size > 0 && client >= 0) {
          const uint32_t length = static_cast<uint32_t>(size);
          uint8_t header[4] = {static_cast<uint8_t>(length >> 24),
                               static_cast<uint8_t>(length >> 16),
                               static_cast<uint8_t>(length >> 8),
                               static_cast<uint8_t>(length)};
          if (!SendAll(client, header, sizeof(header)) ||
              !SendAll(client, datagram.data(), static_cast<size_t>(size))) {
            close(client);
            client = -1;
            pending.clear();
          }
        }
      }
    }
    if (client >= 0) close(client);
  });

  if (!EnsureForward(hdc, serial, kSignalDevicePort, kSignalProxyPort) ||
      !EnsureForward(hdc, serial, kTunnelPort, kTunnelPort)) {
    StopTunnel();
    return false;
  }
  serial_ = serial;
  address_ = address;
  tunnel_ = true;
  return true;
}

void UsbDirectHost::StopTunnel() {
  const std::string hdc = HdcPath();
  if (!serial_.empty()) {
    RemoveForward(hdc, serial_, kTunnelPort, kTunnelPort);
    RemoveForward(hdc, serial_, kSignalDevicePort, kSignalProxyPort);
  }
  StopProxy();
  StopRelay();
  tunnel_ = false;
  usb_mode_ = false;
  serial_.clear();
}

void UsbDirectHost::StopProxy() {
  proxy_stop_ = true;
  if (proxy_listen_ >= 0) {
    shutdown(proxy_listen_, SHUT_RDWR);
    close(proxy_listen_);
    proxy_listen_ = -1;
  }
  if (proxy_thread_.joinable()) proxy_thread_.join();
  for (auto& client : proxy_clients_)
    if (client.joinable()) client.join();
  proxy_clients_.clear();
}

void UsbDirectHost::StopRelay() {
  relay_stop_ = true;
  if (relay_listen_ >= 0) {
    shutdown(relay_listen_, SHUT_RDWR);
    close(relay_listen_);
    relay_listen_ = -1;
  }
  if (relay_udp_ >= 0) {
    close(relay_udp_);
    relay_udp_ = -1;
  }
  if (relay_thread_.joinable()) relay_thread_.join();
}
}  // namespace crossdesk::lan

#else
namespace crossdesk::lan {
UsbDirectHost::UsbDirectHost(AddressProvider address)
    : address_provider_(std::move(address)) {}
UsbDirectHost::~UsbDirectHost() = default;
void UsbDirectHost::Start() {}
void UsbDirectHost::Stop() {}
void UsbDirectHost::Worker() {}
bool UsbDirectHost::StartTunnel(const std::string&, const std::string&) {
  return false;
}
void UsbDirectHost::StopTunnel() {}
std::string UsbDirectHost::FindSerial() const { return {}; }
void UsbDirectHost::StopProxy() {}
void UsbDirectHost::StopRelay() {}
}  // namespace crossdesk::lan
#endif
