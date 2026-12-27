/*
 * Batched media relay for CrossDesk USB direct.
 *
 * TCP side: one client (the tablet) on 127.0.0.1:<tcp-port>; each write carries
 * one or more 4-byte length-prefixed UDP datagrams.
 * UDP sides: listen on <host-ip>:<viewer-port> (tablet MiniRTC candidate) and
 * send to <host-ip>:<host-port> (desktop MiniRTC).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_FRAME 65536
#define BATCH_BYTES (512 * 1024)
#define READ_BYTES (256 * 1024)

static volatile sig_atomic_t running = 1;

static void stop(int signum) {
  (void)signum;
  running = 0;
}

static int parse_port(const char *value) {
  char *end = NULL;
  long port = strtol(value, &end, 10);
  if (!end || *end || port <= 0 || port > 65535) {
    fprintf(stderr, "invalid port: %s\n", value);
    exit(2);
  }
  return (int)port;
}

static double now_seconds(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

typedef struct {
  uint64_t udp_in, udp_out, tcp_in, tcp_out, bytes_in, bytes_out, drops;
  double since;
} counters;

static void report(counters *c) {
  double now = now_seconds();
  double elapsed = now - c->since;
  if (elapsed < 3) return;
  double in_mbps = c->bytes_in * 8.0 / elapsed / 1e6;
  double out_mbps = c->bytes_out * 8.0 / elapsed / 1e6;
  fprintf(stderr,
          "relay %.1f Mbps in / %.1f Mbps out, udp %llu/%llu pps, drops %llu\n",
          in_mbps, out_mbps,
          (unsigned long long)(c->udp_in / (uint64_t)elapsed),
          (unsigned long long)(c->udp_out / (uint64_t)elapsed),
          (unsigned long long)c->drops);
  c->udp_in = c->udp_out = c->tcp_in = c->tcp_out = 0;
  c->bytes_in = c->bytes_out = c->drops = 0;
  c->since = now;
}

static int serve(int client, int udp, const struct sockaddr_in *viewer,
                 counters *c) {
  unsigned char *pending = malloc(BATCH_BYTES + MAX_FRAME + 4);
  unsigned char *incoming = malloc(READ_BYTES + MAX_FRAME + 4);
  unsigned char *datagram = malloc(MAX_FRAME);
  if (!pending || !incoming || !datagram) {
    free(pending);
    free(incoming);
    free(datagram);
    return -1;
  }
  size_t pending_size = 0, pending_offset = 0;
  size_t incoming_size = 0;
  int result = 0;

  while (running) {
    struct pollfd fds[2];
    fds[0].fd = client;
    fds[0].events = POLLIN;
    fds[1].fd = udp;
    fds[1].events = POLLIN;
    if (pending_offset < pending_size) fds[0].events |= POLLOUT;
    int ready = poll(fds, 2, 50);
    if (!running) break;
    if (ready < 0) {
      if (errno == EINTR) continue;
      result = -1;
      break;
    }
    if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
      result = 0;
      break;
    }

    if (fds[1].revents & POLLIN) {
      for (int burst = 0; burst < 128; ++burst) {
        ssize_t size = recvfrom(udp, datagram, MAX_FRAME, MSG_DONTWAIT, NULL, NULL);
        if (size <= 0) break;
        if (pending_size + 4 + (size_t)size > BATCH_BYTES + MAX_FRAME + 4) break;
        uint32_t length = (uint32_t)size;
        pending[pending_size] = (unsigned char)((length >> 24) & 0xff);
        pending[pending_size + 1] = (unsigned char)((length >> 16) & 0xff);
        pending[pending_size + 2] = (unsigned char)((length >> 8) & 0xff);
        pending[pending_size + 3] = (unsigned char)(length & 0xff);
        memcpy(pending + pending_size + 4, datagram, (size_t)size);
        pending_size += 4 + (size_t)size;
        c->udp_in++;
        c->bytes_in += (uint64_t)size;
        if (pending_size - pending_offset >= BATCH_BYTES) break;
      }
    }

    if ((fds[0].revents & POLLOUT) && pending_offset < pending_size) {
      ssize_t written = send(client, pending + pending_offset,
                             pending_size - pending_offset,
                             MSG_NOSIGNAL | MSG_DONTWAIT);
      if (written > 0) {
        pending_offset += (size_t)written;
        c->tcp_out += (uint64_t)written;
        if (pending_offset == pending_size) {
          pending_size = pending_offset = 0;
        } else if (pending_offset > READ_BYTES) {
          memmove(pending, pending + pending_offset, pending_size - pending_offset);
          pending_size -= pending_offset;
          pending_offset = 0;
        }
      } else if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        result = -1;
        break;
      }
    }

    if (fds[0].revents & POLLIN) {
      ssize_t size = recv(client, incoming + incoming_size,
                          READ_BYTES + MAX_FRAME + 4 - incoming_size, 0);
      if (size <= 0) break;
      c->tcp_in += (uint64_t)size;
      incoming_size += (size_t)size;
      size_t offset = 0;
      while (incoming_size - offset >= 4) {
        uint32_t length = ((uint32_t)incoming[offset] << 24) |
                          ((uint32_t)incoming[offset + 1] << 16) |
                          ((uint32_t)incoming[offset + 2] << 8) |
                          (uint32_t)incoming[offset + 3];
        if (length == 0 || length > MAX_FRAME) {
          c->drops++;
          result = -1;
          break;
        }
        if (incoming_size - offset < 4 + length) break;
        ssize_t written = sendto(udp, incoming + offset + 4, length, MSG_DONTWAIT,
                                 (const struct sockaddr *)viewer, sizeof(*viewer));
        if (written > 0) {
          c->udp_out++;
          c->bytes_out += (uint64_t)written;
        } else {
          c->drops++;
        }
        offset += 4 + length;
      }
      if (result < 0) break;
      if (offset) {
        memmove(incoming, incoming + offset, incoming_size - offset);
        incoming_size -= offset;
      }
    }
    report(c);
  }

  free(pending);
  free(incoming);
  free(datagram);
  return result;
}

int main(int argc, char **argv) {
  const char *host_ip = NULL;
  int tcp_port = 48612, viewer_port = 48610, host_port = 48611;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--host-ip") && i + 1 < argc) host_ip = argv[++i];
    else if (!strcmp(argv[i], "--tcp-port") && i + 1 < argc) tcp_port = parse_port(argv[++i]);
    else if (!strcmp(argv[i], "--viewer-port") && i + 1 < argc) viewer_port = parse_port(argv[++i]);
    else if (!strcmp(argv[i], "--host-port") && i + 1 < argc) host_port = parse_port(argv[++i]);
    else {
      fprintf(stderr, "usage: %s --host-ip IP [--tcp-port P] [--viewer-port P] [--host-port P]\n", argv[0]);
      return 2;
    }
  }
  if (!host_ip) {
    fprintf(stderr, "--host-ip is required\n");
    return 2;
  }

  signal(SIGINT, stop);
  signal(SIGTERM, stop);

  struct sockaddr_in listen_addr;
  memset(&listen_addr, 0, sizeof(listen_addr));
  listen_addr.sin_family = AF_INET;
  listen_addr.sin_port = htons((uint16_t)tcp_port);
  listen_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  int listener = socket(AF_INET, SOCK_STREAM, 0);
  int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  if (listener < 0 ||
      bind(listener, (struct sockaddr *)&listen_addr, sizeof(listen_addr)) != 0 ||
      listen(listener, 1) != 0) {
    perror("relay tcp listen");
    return 1;
  }

  struct sockaddr_in viewer;
  memset(&viewer, 0, sizeof(viewer));
  viewer.sin_family = AF_INET;
  viewer.sin_port = htons((uint16_t)host_port);
  if (inet_pton(AF_INET, host_ip, &viewer.sin_addr) != 1) {
    fprintf(stderr, "invalid host ip: %s\n", host_ip);
    return 2;
  }

  int udp = socket(AF_INET, SOCK_DGRAM, 0);
  int buffer = 4 * 1024 * 1024;
  setsockopt(udp, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
  struct sockaddr_in udp_addr;
  memset(&udp_addr, 0, sizeof(udp_addr));
  udp_addr.sin_family = AF_INET;
  udp_addr.sin_port = htons((uint16_t)viewer_port);
  if (udp < 0 || inet_pton(AF_INET, host_ip, &udp_addr.sin_addr) != 1 ||
      bind(udp, (struct sockaddr *)&udp_addr, sizeof(udp_addr)) != 0) {
    perror("relay udp bind");
    return 1;
  }

  fprintf(stderr, "media relay listening tcp:127.0.0.1:%d udp:%s:%d -> %s:%d\n",
          tcp_port, host_ip, viewer_port, host_ip, host_port);

  while (running) {
    struct pollfd pfd = {listener, POLLIN, 0};
    int ready = poll(&pfd, 1, 500);
    if (ready <= 0) continue;
    int client = accept(listener, NULL, NULL);
    if (client < 0) continue;
    int one = 1;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int send_buffer = 4 * 1024 * 1024;
    setsockopt(client, SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer));
    fprintf(stderr, "tablet media tunnel connected\n");
    counters stats;
    memset(&stats, 0, sizeof(stats));
    stats.since = now_seconds();
    serve(client, udp, &viewer, &stats);
    close(client);
    fprintf(stderr, "tablet media tunnel closed\n");
  }

  close(udp);
  close(listener);
  return 0;
}
