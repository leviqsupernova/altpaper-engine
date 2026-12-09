#pragma once

// Zero-copy frame channel: a producer exports a small ring of dmabufs, hands
// their fds to each consumer once (SCM_RIGHTS), then sends only the index of
// the newest buffer.  Plain POSIX/C++ because the scene engine child, the
// daemon and the Plasma plugin all share it.
//
// A published buffer stays "busy" for a consumer until that consumer releases
// it, so the producer never draws into a buffer that may be on screen.  GPU
// producer announces an index only after a fence says the GPU finished it.

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace anispaper::dmabuf {

constexpr uint32_t kMagic = 0x42444e41;  // "ANDB"
constexpr uint32_t kMaxBuffers = 4;
constexpr uint32_t kMaxPlanes = 4;
constexpr uint64_t kModifierInvalid = 0x00ffffffffffffffULL;

enum Type : uint32_t {
    kBuffer = 1,   // producer -> consumer, carries one fd per plane
    kFrame = 2,    // producer -> consumer, `index` is the newest picture
    kRelease = 3,  // consumer -> producer, `index` is free again
    kFailed = 4,   // consumer -> producer, the buffers cannot be imported
    kEnd = 5,      // producer -> consumer, this stream is over
    kNeedCpu = 6,  // consumer -> producer, `index` 0 = stop reading frames back
    kSnapshot = 7, // consumer -> producer, read one frame back to shared memory
};

struct Message {
    uint32_t magic = kMagic;
    uint32_t type = 0;
    uint32_t generation = 0;  // bumps whenever the buffer set is replaced
    uint32_t index = 0;
    uint32_t count = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fourcc = 0;
    uint32_t planes = 0;
    uint32_t reserved = 0;
    uint64_t modifier = kModifierInvalid;
    uint64_t frameNo = 0;
    uint32_t stride[kMaxPlanes] = {};
    uint32_t offset[kMaxPlanes] = {};
};

// One exported buffer: its description plus the owned plane fds.
struct Buffer {
    Message info;
    int fd[kMaxPlanes] = {-1, -1, -1, -1};
};

inline void closeFds(Buffer& buffer) {
    for (int& fd : buffer.fd) {
        if (fd >= 0) ::close(fd);
        fd = -1;
    }
}

inline void closeFds(std::vector<Buffer>& buffers) {
    for (Buffer& buffer : buffers) closeFds(buffer);
    buffers.clear();
}

// `name` must already be a safe file name (see sanitizeBridgeOutput).
inline std::string socketPath(const std::string& name,
                              const char* runtime = ::getenv("XDG_RUNTIME_DIR")) {
    return std::string(runtime ? runtime : "/tmp") + "/anispaper-frames-" + name + ".sock";
}

inline bool fillAddress(const std::string& path, sockaddr_un& address) {
    address = {};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) return false;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    return true;
}

inline int connectTo(const std::string& path) {
    sockaddr_un address;
    if (!fillAddress(path, address)) return -1;
    const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// Never blocks: a peer that stopped reading must not stall the producer.
inline bool send(int socket, const Message& message, const int* fds = nullptr, int fdCount = 0) {
    iovec io{const_cast<Message*>(&message), sizeof(message)};
    msghdr header{};
    header.msg_iov = &io;
    header.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * kMaxPlanes)] = {};
    if (fdCount > 0) {
        header.msg_control = control;
        header.msg_controllen = CMSG_SPACE(sizeof(int) * fdCount);
        cmsghdr* rights = CMSG_FIRSTHDR(&header);
        rights->cmsg_level = SOL_SOCKET;
        rights->cmsg_type = SCM_RIGHTS;
        rights->cmsg_len = CMSG_LEN(sizeof(int) * fdCount);
        std::memcpy(CMSG_DATA(rights), fds, sizeof(int) * fdCount);
    }
    return ::sendmsg(socket, &header, MSG_NOSIGNAL | MSG_DONTWAIT) == sizeof(message);
}

// 1 = message read, 0 = nothing pending, -1 = peer gone or malformed.
// Received fds are stored in `out.fd`; the caller owns them.
inline int receive(int socket, Buffer& out) {
    out = Buffer{};
    iovec io{&out.info, sizeof(out.info)};
    msghdr header{};
    header.msg_iov = &io;
    header.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * kMaxPlanes)] = {};
    header.msg_control = control;
    header.msg_controllen = sizeof(control);
    const ssize_t got = ::recvmsg(socket, &header, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (got < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    for (cmsghdr* c = CMSG_FIRSTHDR(&header); c; c = CMSG_NXTHDR(&header, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        const size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        std::memcpy(out.fd, CMSG_DATA(c),
                    sizeof(int) * (count < kMaxPlanes ? count : kMaxPlanes));
    }
    if (got != sizeof(out.info) || out.info.magic != kMagic ||
        (header.msg_flags & MSG_CTRUNC) || out.info.planes > kMaxPlanes) {
        closeFds(out);
        return -1;
    }
    return 1;
}

// A message without fds: releases, failures and requests.
inline bool signal(int socket, Type type, uint32_t index = 0, uint32_t generation = 0) {
    Message message;
    message.type = type;
    message.index = index;
    message.generation = generation;
    return send(socket, message);
}

// Consumer side of the buffer hand-over: takes over one kBuffer message and
// returns true once `ring` holds the whole set.
inline bool collect(std::vector<Buffer>& ring, Buffer& message) {
    const Message& info = message.info;
    if (info.index == 0) closeFds(ring);
    if (info.count == 0 || info.count > kMaxBuffers || info.index != ring.size()) {
        closeFds(message);
        return false;
    }
    ring.push_back(message);
    return ring.size() == info.count;
}

// Producer side of the channel, for any number of consumers.  All calls are
// non-blocking; run service() whenever fds() are readable (or once per frame).
class Server {
public:
    Server() = default;
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    ~Server() { close(); }

    bool listen(const std::string& path) {
        close();
        sockaddr_un address;
        if (!fillAddress(path, address)) return false;
        listenFd_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (listenFd_ < 0) return false;
        ::unlink(path.c_str());
        if (::bind(listenFd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::chmod(path.c_str(), 0600) != 0 || ::listen(listenFd_, 8) != 0) {
            close();
            return false;
        }
        path_ = path;
        return true;
    }

    // Takes ownership of the fds in `buffers`.
    void setBuffers(std::vector<Buffer> buffers) {
        closeFds(buffers_);
        buffers_ = std::move(buffers);
        ++generation_;
        hasFrame_ = false;
        for (Client& client : clients_) {
            client.held = 0;
            sendBuffers(client);
        }
        dropDead();
    }

    void publish(uint32_t index, uint64_t frameNo) {
        if (index >= buffers_.size()) return;
        latest_ = Message{};
        latest_.type = kFrame;
        latest_.generation = generation_;
        latest_.index = index;
        latest_.frameNo = frameNo;
        hasFrame_ = true;
        for (Client& client : clients_) sendFrame(client);
        dropDead();
    }

    // Drops the stream: consumers hide their zero-copy picture.
    void end() {
        if (buffers_.empty()) return;  // called once per CPU frame: only the first counts
        Message message;
        message.type = kEnd;
        for (Client& client : clients_) {
            if (!client.failed && !send(client.fd, message)) client.dead = true;
        }
        setBuffers({});
    }

    bool busy(uint32_t index) const {
        for (const Client& client : clients_) {
            if (client.held & (1u << index)) return true;
        }
        return false;
    }

    // A buffer the producer may draw into, preferring one that is not the
    // newest published picture.  -1 when every buffer is still in use.
    int acquire() const {
        int latest = -1;
        for (uint32_t i = 0; i < buffers_.size(); ++i) {
            if (busy(i)) continue;
            if (hasFrame_ && i == latest_.index) {
                latest = static_cast<int>(i);
                continue;
            }
            return static_cast<int>(i);
        }
        return latest;
    }

    void service() {
        while (listenFd_ >= 0) {
            const int fd = ::accept4(listenFd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd < 0) break;
            clients_.push_back(Client{fd});
            sendBuffers(clients_.back());
            if (hasFrame_) sendFrame(clients_.back());
        }
        for (Client& client : clients_) {
            Buffer incoming;
            int state = 0;
            while (!client.dead && (state = receive(client.fd, incoming)) == 1) {
                const Message& m = incoming.info;
                if (m.type == kRelease && m.generation == generation_ && m.index < kMaxBuffers) {
                    client.held &= ~(1u << m.index);
                } else if (m.type == kFailed) {
                    // Nothing more is sent to it, so it holds nothing.
                    client.failed = true;
                    client.held = 0;
                } else if (m.type == kNeedCpu) {
                    client.needsCpu = m.index != 0;
                } else if (m.type == kSnapshot) {
                    snapshotRequested_ = true;
                }
                closeFds(incoming);
            }
            if (state < 0) client.dead = true;
        }
        dropDead();
    }

    // True when some consumer (or no consumer at all) still reads CPU frames.
    bool cpuNeeded() const {
        if (clients_.empty()) return true;
        for (const Client& client : clients_) {
            if (client.needsCpu || client.failed) return true;
        }
        return false;
    }

    bool takeSnapshotRequest() {
        const bool requested = snapshotRequested_;
        snapshotRequested_ = false;
        return requested;
    }

    int listenFd() const { return listenFd_; }
    std::vector<int> clientFds() const {
        std::vector<int> fds;
        for (const Client& client : clients_) fds.push_back(client.fd);
        return fds;
    }

    void close() {
        for (Client& client : clients_) ::close(client.fd);
        clients_.clear();
        closeFds(buffers_);
        if (listenFd_ >= 0) ::close(listenFd_);
        listenFd_ = -1;
        if (!path_.empty()) ::unlink(path_.c_str());
        path_.clear();
        hasFrame_ = false;
    }

private:
    struct Client {
        int fd = -1;
        uint32_t held = 0;
        bool dead = false;
        bool failed = false;
        bool needsCpu = true;
    };

    void sendBuffers(Client& client) {
        if (client.failed) return;
        for (uint32_t i = 0; i < buffers_.size(); ++i) {
            Message message = buffers_[i].info;
            message.type = kBuffer;
            message.generation = generation_;
            message.index = i;
            message.count = static_cast<uint32_t>(buffers_.size());
            if (!send(client.fd, message, buffers_[i].fd, static_cast<int>(message.planes))) {
                client.dead = true;
                return;
            }
        }
    }

    void sendFrame(Client& client) {
        if (client.dead || client.failed) return;
        if (send(client.fd, latest_)) {
            client.held |= 1u << latest_.index;
        } else {
            client.dead = true;
        }
    }

    void dropDead() {
        for (size_t i = clients_.size(); i-- > 0;) {
            if (!clients_[i].dead) continue;
            ::close(clients_[i].fd);
            clients_.erase(clients_.begin() + static_cast<long>(i));
        }
    }

    std::string path_;
    int listenFd_ = -1;
    std::vector<Client> clients_;
    std::vector<Buffer> buffers_;
    Message latest_;
    bool hasFrame_ = false;
    bool snapshotRequested_ = false;
    uint32_t generation_ = 0;
};

}  // namespace anispaper::dmabuf
