#include "network_cutoff.h"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <netdb.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>

namespace {

std::atomic<bool> g_offline{false};

#if defined(__x86_64__)
constexpr unsigned kArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
constexpr unsigned kArch = AUDIT_ARCH_AARCH64;
#else
constexpr unsigned kArch = 0;  // unknown: refuse rather than half a filter
#endif

// A kernel filter rather than a rule per web feature: preconnect, WebRTC and
// WebTransport all get past Chromium's request interceptor, and none of them
// gets past having no socket.
bool installFilter() {
  const sock_filter code[] = {
      /*  0 */ BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
      /*  1 */ BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kArch, 1, 0),
      /*  2 */ BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
      /*  3 */ BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
      /*  4 */ BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 6, 0),  // x32 numbers
      /*  5 */ BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_io_uring_setup, 5, 0),
      /*  6 */ BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_io_uring_enter, 4, 0),
      /*  7 */ BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_socket, 0, 4),
      /*  8 */ BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, args[0])),
      /*  9 */ BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AF_UNIX, 2, 0),
      /* 10 */ BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AF_NETLINK, 1, 0),  // the kernel only
      /* 11 */ BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
      /* 12 */ BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  const sock_fprog program{sizeof(code) / sizeof(code[0]), const_cast<sock_filter *>(code)};
  // TSYNC: every thread, Chromium's network service included.
  return kArch != 0 && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
         syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program) == 0;
}

// Shuts down every connection, which fails what is waiting on it, and puts a
// socket nobody listens to in the place of every other internet socket (an
// unconnected one could still connect or send).
bool cutOpenSockets() {
  int dead[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, dead) != 0) return false;
  close(dead[1]);
  DIR *descriptors = opendir("/proc/self/fd");
  if (!descriptors) {
    close(dead[0]);
    return false;
  }
  bool cut = true;
  while (const dirent *entry = readdir(descriptors)) {
    const int fd = std::atoi(entry->d_name);
    int domain = 0;
    int type = 0;
    socklen_t size = sizeof(domain);
    if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &size) != 0 ||
        (domain != AF_INET && domain != AF_INET6)) {
      continue;
    }
    size = sizeof(type);
    const bool connection = getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) == 0 &&
                            type == SOCK_STREAM && shutdown(fd, SHUT_RDWR) == 0;
    if (!connection && dup3(dead[0], fd, O_CLOEXEC) < 0) cut = false;
  }
  closedir(descriptors);
  close(dead[0]);
  return cut;
}

}  // namespace

// Stands in front of libc's for the whole process: Chromium resolves through it.
extern "C" __attribute__((visibility("default"))) int getaddrinfo(const char *node,
                                                                  const char *service,
                                                                  const addrinfo *hints,
                                                                  addrinfo **result) {
  static const auto real = reinterpret_cast<decltype(&getaddrinfo)>(dlsym(RTLD_NEXT, "getaddrinfo"));
  if (g_offline) {
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) {
      std::fputs("ANISPAPER_AUDIO offline: name lookup refused\n", stderr);
    }
    return EAI_FAIL;
  }
  return real(node, service, hints, result);
}

bool networkRefused() { return g_offline; }

bool cutOffNetwork() {
  static const bool done = [] {  // tried once
    g_offline = true;
    if (!installFilter()) {
      g_offline = false;  // nothing was taken away: the page keeps its network
      return false;
    }
    return cutOpenSockets();
  }();
  return done;
}
