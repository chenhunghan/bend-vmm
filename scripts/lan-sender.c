// Exercise the sender extracted from the compiled pin by lan-sender.py.
// No hypervisor. On macOS all socket and filesystem calls are simulated.
// On Linux run the connected path against actual Unix datagrams as well.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

typedef uint64_t u64;
static int opened, closed, connected, sends, fail_at, failure;
static char source[108], previous[108];
static uint8_t bytes[70000];
static size_t used;

#ifdef MOCK_LAN
static int live = 1, generation = 1;
static char bound[108];
static int fake_stat(const char *path, struct stat *st) {
  assert(strstr(path, ".sock"));
  st->st_mode = S_IFSOCK;
  st->st_ino = generation;
  st->st_dev = 1;
  return live ? 0 : -1;
}
static int fake_bind(const struct sockaddr *p) {
  strcpy(bound, ((const struct sockaddr_un *)p)->sun_path);
  assert(!strstr(bound, ".sock"));
  return 0;
}
#define socket(a,b,c) (++opened + 100)
#define bind(fd,p,n) fake_bind(p)
#define connect(fd,p,n) ((void)(p), connected++, 0)
static int fake_close(int fd) {
  assert(fd > 100);
  closed++;
  return 0;
}
static int fake_unlink(const char *path) {
  assert(!strcmp(path, bound));
  return 0;
}
#define close fake_close
#define fcntl(fd,cmd,flags) (0)
#define chmod(path,mode) (0)
#define unlink fake_unlink
#define setsockopt(fd,level,key,p,n) ((void)(p))
#define lstat(path,st) fake_stat(path,st)
#else
#ifndef __linux__
#error Live test requires Linux
#endif
static int rx;
static int count_socket(int domain, int type, int protocol) {
  opened++;
  return socket(domain, type, protocol);
}
static int count_connect(int fd, const struct sockaddr *p, socklen_t n) {
  connected++;
  return connect(fd, p, n);
}
static int count_close(int fd) {
  closed++;
  return close(fd);
}
#define socket count_socket
#define connect count_connect
#define close count_close
#endif

static ssize_t capture(int fd, struct msghdr *m, int flags) {
  assert(fd >= 0 && !m->msg_name && !m->msg_namelen && flags == MSG_DONTWAIT);
  if (++sends == fail_at) {
    errno = failure;
    return -1;
  }
  size_t start = used;
  for (size_t i = 0; i < (size_t)m->msg_iovlen; i++) {
    size_t n = m->msg_iov[i].iov_len;
    assert(used + n <= sizeof bytes);
    memcpy(bytes + used, m->msg_iov[i].iov_base, n);
    used += n;
  }
  assert(used - start <= 2048);
#ifdef MOCK_LAN
  strcpy(source, bound);
#else
  assert(fcntl(fd, F_GETFD) & FD_CLOEXEC);
  assert(fcntl(fd, F_GETFL) & O_NONBLOCK);
  assert(sendmsg(fd, m, flags) == (ssize_t)(used - start));
  uint8_t buf[2048];
  struct sockaddr_un from = {0};
  socklen_t len = sizeof from;
  ssize_t n = recvfrom(rx, buf, sizeof buf, MSG_DONTWAIT, (struct sockaddr *)&from, &len);
  assert(n == (ssize_t)(used - start) && !memcmp(buf, bytes + start, n));
  assert(from.sun_path[0] && !strstr(from.sun_path, ".sock"));
  assert(access(from.sun_path, F_OK) < 0 && errno == ENOENT);
  strcpy(source, from.sun_path);
#endif
  return (ssize_t)(used - start);
}
#define sendmsg capture
#define HVF_TEST_CONNECTED_LAN 1
#include "sender.h"
#undef socket
#undef close
#undef unlink
#undef bind

static const char name[] = "52-54-01-0a-00-03.sock";
static uint8_t payload[HVF_LAN_FRAME];
static void frame(size_t n) {
  used = 0;
  struct iovec v[] = {{payload, 37}, {payload + 37, n - 37}};
  hvf_lan_sendto(name, v, 2, n);
}

#ifndef MOCK_LAN
static int receiver(struct sockaddr_un *a) {
  int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
  assert(fd >= 0 && bind(fd, (struct sockaddr *)a, sizeof *a) == 0);
  return fd;
}
#endif

int main(void) {
  strcpy(hvf_lan.dir, ".");
#ifndef MOCK_LAN
  struct sockaddr_un addr;
  assert(hvf_lan_addr(&addr, name) == 0);
  rx = receiver(&addr);
#endif
  for (size_t i = 0; i < sizeof payload; i++) payload[i] = i % 251;
  frame(1500);
  assert(used == 1500 && !memcmp(bytes, payload, used));
  strcpy(previous, source);
  frame(2048);
  assert(used == 2048 && sends == 2);
  frame(sizeof payload);
  assert(sends == 35 && connected == 1 && !strcmp(previous, source));
  uint32_t whole = 0;
  for (size_t i = 0; i < used; i += HVF_LAN_DGRAM) {
    size_t n = used - i > HVF_LAN_DGRAM ? HVF_LAN_DGRAM : used - i;
    whole = hvf_lan_piece(source, bytes + i, n);
  }
  assert(whole == sizeof payload && !memcmp(hvf_lan.held, payload, whole));
  fail_at = sends + 2;
  failure = EAGAIN;
  frame(sizeof payload);
  assert(sends == fail_at && hvf_tx.count == 1);
  frame(64);
  assert(connected == 1 && used == 64);
  fail_at = sends + 1;
  failure = ECONNRESET;
  frame(64);
  assert(hvf_tx.count == 0 && closed == 1 && !used);
  frame(64);
  assert(connected == 2 && strcmp(previous, source));
  strcpy(previous, source);
#ifdef MOCK_LAN
  generation++;
#else
  int old = rx;
  assert(unlink(name) == 0);
  rx = receiver(&addr);
#endif
  frame(64);
  assert(connected == 3 && closed == 2 && strcmp(previous, source));
#ifdef MOCK_LAN
  live = 0;
#else
  close(old);
  assert(unlink(name) == 0);
  close(rx);
#endif
  frame(64);
  assert(!used && !hvf_tx.count && opened == closed);
#ifndef MOCK_LAN
  // Each sender has its own VMM state. Keep two real partial frames at
  // the receiver and check that recvfrom identifies their senders.
  rx = receiver(&addr);
  int fds[2];
  assert(pipe(fds) == 0);
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    close(fds[0]);
    payload[0] = 77;
    frame(2049);
    assert(write(fds[1], source, sizeof source) == sizeof source);
    assert(write(fds[1], bytes, used) == (ssize_t)used);
    hvf_tx_stop();
    _exit(0);
  }
  close(fds[1]);
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  uint8_t other[2049 + 24];
  assert(read(fds[0], previous, sizeof previous) == sizeof previous);
  assert(read(fds[0], other, sizeof other) == sizeof other);
  close(fds[0]);
  frame(2049);
  assert(used == sizeof other && strcmp(previous, source));
  assert(!hvf_lan_piece(previous, other, 2048));
  assert(!hvf_lan_piece(source, bytes, 2048));
  assert(hvf_lan_piece(previous, other + 2048, 25) == 2049 && hvf_lan.held[0] == 77);
  assert(hvf_lan_piece(source, bytes + 2048, 25) == 2049 && hvf_lan.held[0] == 0);
  assert(unlink(name) == 0);
  close(rx);
#endif
#ifdef MOCK_LAN
  live = 1;
  frame(64);
  assert(hvf_tx.count == 1);
  // Fill the table. An extra peer cannot evict an active sender.
  struct iovec one = {payload, 64};
  for (int i = 1; i < HVF_LAN_PEERS; i++) {
    char peer[32];
    snprintf(peer, sizeof peer, "peer-%d.sock", i);
    hvf_lan_sendto(peer, &one, 1, 64);
  }
  assert(hvf_tx.count == HVF_LAN_PEERS);
  int before = opened;
  hvf_lan_sendto("extra.sock", &one, 1, 64);
  assert(hvf_tx.warned && opened == before && hvf_tx.count == HVF_LAN_PEERS);
  // All old names now refer to other inodes. Reclaim stale senders.
  generation++;
  hvf_lan_sendto("extra.sock", &one, 1, 64);
  assert(hvf_tx.count == 1 && opened == before + 1);
#endif
  hvf_lan_leave();
  hvf_lan_leave();
  frame(64);
  assert(!used && opened == closed);
  puts("PASS connected LAN sender, fragments, pressure, replacement and teardown");
}
