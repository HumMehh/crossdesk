#ifndef _MOBILE_USB_RELAY_H_
#define _MOBILE_USB_RELAY_H_

#include <cstdint>
#include <string>

namespace crossdesk::harmony {
// Batched UDP <-> TCP relay for the USB direct tunnel. The TCP side carries
// length-prefixed datagrams over one hdc reverse-forward; batching keeps the
// per-packet userspace overhead low for high-bitrate video.
__attribute__((visibility("default"))) bool MobileStartUsbRelay(
    uint32_t tcp_port, uint32_t viewer_udp_port, uint32_t host_udp_port);
__attribute__((visibility("default"))) void MobileStopUsbRelay();
__attribute__((visibility("default"))) std::string MobileUsbRelayStats();
}

#endif
