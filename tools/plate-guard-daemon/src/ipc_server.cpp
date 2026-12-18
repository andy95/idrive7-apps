#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ipc_server.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace pg {

namespace {
void ensureParentDir(const std::string &path) {
    auto slash = path.rfind('/');
    if (slash == std::string::npos || slash == 0) return;
    std::string dir = path.substr(0, slash);
    mkdir(dir.c_str(), 0755);
}
} // namespace

IpcServer::IpcServer(std::string socketPath) : socketPath_(std::move(socketPath)) {}

IpcServer::~IpcServer() { stop(); }

bool IpcServer::start(std::string *err) {
    stop();
    ensureParentDir(socketPath_);
    unlink(socketPath_.c_str());

    listenFd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listenFd_ < 0) {
        if (err) *err = std::string("socket failed: ") + std::strerror(errno);
        return false;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (socketPath_.size() >= sizeof(addr.sun_path)) {
        if (err) *err = "socket path too long";
        stop();
        return false;
    }
    std::strncpy(addr.sun_path, socketPath_.c_str(), sizeof(addr.sun_path) - 1);
    if (bind(listenFd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        if (err) *err = std::string("bind failed: ") + std::strerror(errno);
        stop();
        return false;
    }
    chmod(socketPath_.c_str(), 0666);

    if (listen(listenFd_, 8) != 0) {
        if (err) *err = std::string("listen failed: ") + std::strerror(errno);
        stop();
        return false;
    }
    return true;
}

void IpcServer::stop() {
    for (auto &c : clients_) {
        if (c.fd >= 0) close(c.fd);
    }
    clients_.clear();
    if (listenFd_ >= 0) {
        close(listenFd_);
        listenFd_ = -1;
    }
    if (!socketPath_.empty()) unlink(socketPath_.c_str());
}

bool IpcServer::waitEvents(int timeoutMs) {
    if (listenFd_ < 0) return false;
    std::vector<pollfd> fds;
    fds.reserve(1 + clients_.size());
    fds.push_back({listenFd_, POLLIN, 0});
    for (const auto &c : clients_) {
        if (c.fd >= 0) fds.push_back({c.fd, POLLIN, 0});
    }
    int rc = ::poll(fds.data(), static_cast<nfds_t>(fds.size()), timeoutMs);
    if (rc <= 0) return false;
    for (const auto &p : fds) {
        if (p.revents & (POLLIN | POLLERR | POLLHUP)) return true;
    }
    return false;
}

void IpcServer::poll(const CommandHandler &onCmd, bool *outNewClient, bool *outHadCmd) {
    if (outNewClient) *outNewClient = false;
    if (outHadCmd) *outHadCmd = false;
    if (listenFd_ < 0) return;

    while (clients_.size() < 8) {
        int cfd = accept4(listenFd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) break;
        clients_.push_back({cfd, {}});
        if (outNewClient) *outNewClient = true;
    }

    char buf[2048];
    for (size_t i = 0; i < clients_.size();) {
        ssize_t n = recv(clients_[i].fd, buf, sizeof(buf), 0);
        if (n > 0) {
            clients_[i].inBuf.append(buf, static_cast<size_t>(n));
            if (clients_[i].inBuf.size() > 16384) clients_[i].inBuf.clear();
            size_t pos;
            while ((pos = clients_[i].inBuf.find('\n')) != std::string::npos) {
                std::string line = clients_[i].inBuf.substr(0, pos);
                clients_[i].inBuf.erase(0, pos + 1);
                if (!line.empty() && onCmd) {
                    if (outHadCmd) *outHadCmd = true;
                    onCmd(line);
                }
            }
            i++;
        } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            close(clients_[i].fd);
            clients_.erase(clients_.begin() + static_cast<long>(i));
        } else {
            i++;
        }
    }
}

void IpcServer::broadcast(const std::string &jsonLine) {
    if (clients_.empty()) return;
    std::string payload = jsonLine + "\n";
    for (size_t i = 0; i < clients_.size();) {
        ssize_t sent = send(clients_[i].fd, payload.data(), payload.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            close(clients_[i].fd);
            clients_.erase(clients_.begin() + static_cast<long>(i));
        } else {
            i++;
        }
    }
}

} // namespace pg
