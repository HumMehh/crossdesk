import { socket } from '@kit.NetworkKit';
import bridge from 'libcrossdesk.so';

const usbAddress: string = '127.0.0.1';
export const usbSignalPort: number = 52888;
export const usbViewerMediaPort: number = 48610;
export const usbHostMediaPort: number = 48611;
export const usbTunnelPort: number = 48612;
const maxDatagram: number = 65536;

// The tablet side of the USB tunnel. Media stays UDP for MiniRTC; this class
// only forwards datagrams through one framed TCP stream opened over hdc rport.
export class MobileUsbTunnel {
  private udp?: socket.UDPSocket;
  private tcp?: socket.TCPSocket;
  private buffer: Uint8Array = new Uint8Array(0);
  private stopped: boolean = false;
  private native: boolean = false;
  private closedNotified: boolean = false;
  onClosed: () => void = () => {};

  async start(): Promise<void> {
    if (this.udp || this.tcp || this.native || this.stopped) return;
    if (bridge.mobileStartUsbRelay(usbTunnelPort, usbViewerMediaPort, usbHostMediaPort)) {
      this.native = true;
      return;
    }
    const udp = socket.constructUDPSocketInstance();
    const tcp = socket.constructTCPSocketInstance();
    try {
      udp.on('message', (info: socket.SocketMessageInfo) => {
        if (this.stopped || !info.message) return;
        this.sendFrame(new Uint8Array(info.message));
      });
      udp.on('error', () => this.closed());
      await udp.bind({ address: usbAddress, port: usbHostMediaPort, family: 1 });
      tcp.on('message', (info: socket.SocketMessageInfo) => {
        if (this.stopped || !info.message) return;
        this.ingest(new Uint8Array(info.message));
      });
      tcp.on('close', () => this.closed());
      tcp.on('error', () => this.closed());
      await tcp.connect({ address: { address: usbAddress, port: usbTunnelPort, family: 1 }, timeout: 5000 });
      if (this.stopped) {
        await tcp.close().catch(() => {});
        await udp.close().catch(() => {});
        return;
      }
      this.udp = udp;
      this.tcp = tcp;
    } catch {
      this.stopped = true;
      this.udp = undefined;
      this.tcp = undefined;
      await tcp.close().catch(() => {});
      await udp.close().catch(() => {});
      throw new Error('USB tunnel unavailable');
    }
  }

  stop(): void {
    if (this.native) {
      this.native = false;
      this.stopped = true;
      this.closedNotified = true;
      bridge.mobileStopUsbRelay();
      return;
    }
    if (this.stopped && !this.udp && !this.tcp) return;
    this.stopped = true;
    this.closedNotified = true;
    const udp = this.udp, tcp = this.tcp;
    this.udp = undefined;
    this.tcp = undefined;
    this.buffer = new Uint8Array(0);
    if (tcp) tcp.close().catch(() => {});
    if (udp) udp.close().catch(() => {});
  }

  private closed(): void {
    if (this.closedNotified) return;
    this.closedNotified = true;
    this.stopped = true;
    this.udp = undefined;
    this.tcp = undefined;
    this.buffer = new Uint8Array(0);
    this.onClosed();
  }

  private sendFrame(payload: Uint8Array): void {
    if (!this.tcp || payload.length > maxDatagram) return;
    const frame = new Uint8Array(4 + payload.length);
    frame[0] = (payload.length >>> 24) & 0xff;
    frame[1] = (payload.length >>> 16) & 0xff;
    frame[2] = (payload.length >>> 8) & 0xff;
    frame[3] = payload.length & 0xff;
    frame.set(payload, 4);
    this.tcp.send({ data: frame.buffer }).catch(() => this.closed());
  }

  private sendDatagram(payload: Uint8Array): void {
    if (!this.udp || !payload.length) return;
    const options: socket.UDPSendOptions = {
      data: payload.buffer,
      address: { address: usbAddress, port: usbViewerMediaPort, family: 1 }
    };
    this.udp.send(options).catch(() => this.closed());
  }

  private ingest(data: Uint8Array): void {
    if (!data.length) return;
    const next = new Uint8Array(this.buffer.length + data.length);
    next.set(this.buffer);
    next.set(data, this.buffer.length);
    this.buffer = next;
    while (this.buffer.length >= 4) {
      const length = ((this.buffer[0] << 24) | (this.buffer[1] << 16) |
        (this.buffer[2] << 8) | this.buffer[3]) >>> 0;
      if (length === 0 || length > maxDatagram) {
        this.closed();
        return;
      }
      if (this.buffer.length < 4 + length) return;
      const payload = this.buffer.slice(4, 4 + length);
      this.buffer = this.buffer.slice(4 + length);
      this.sendDatagram(payload);
    }
  }
}
