/*
 * USB direct host service.
 *
 * Keeps the fixed reverse-forward and relay topology alive while an hdc
 * device is attached, so the tablet can reach the LAN listener through USB.
 */

#ifndef _LAN_USB_DIRECT_HOST_H_
#define _LAN_USB_DIRECT_HOST_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace crossdesk::lan {
class UsbDirectHost {
 public:
  using AddressProvider = std::function<std::string()>;

  explicit UsbDirectHost(AddressProvider address);
  ~UsbDirectHost();

  UsbDirectHost(const UsbDirectHost&) = delete;
  UsbDirectHost& operator=(const UsbDirectHost&) = delete;

  void Start();
  void Stop();
  bool usb_mode() const { return usb_mode_.load(); }

 private:
  void Worker();
  bool StartTunnel(const std::string& serial, const std::string& address);
  void StopTunnel();
  std::string FindSerial() const;
  void StopProxy();
  void StopRelay();

  AddressProvider address_provider_;
  std::thread worker_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> usb_mode_{false};
  std::atomic<bool> tunnel_{false};
  std::string serial_;
  std::string address_;

  std::atomic<bool> proxy_stop_{false};
  std::thread proxy_thread_;
  std::vector<std::thread> proxy_clients_;
  int proxy_listen_ = -1;

  std::atomic<bool> relay_stop_{false};
  std::thread relay_thread_;
  int relay_listen_ = -1;
  int relay_udp_ = -1;
};
}  // namespace crossdesk::lan

#endif
