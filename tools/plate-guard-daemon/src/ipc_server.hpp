#pragma once
#include <functional>
#include <string>
#include <vector>

namespace pg {

class IpcServer {
public:
    using CommandHandler = std::function<void(const std::string &jsonLine)>;

    explicit IpcServer(std::string socketPath = "/run/plate-guard/ctl.sock");
    ~IpcServer();

    bool start(std::string *err);
    void stop();

    // Blocks in POSIX poll() until socket activity or timeoutMs (-1 = infinite).
    // Returns true if listenFd or any client fd became readable.
    bool waitEvents(int timeoutMs);

    void poll(const CommandHandler &onCmd, bool *outNewClient = nullptr, bool *outHadCmd = nullptr);
    void broadcast(const std::string &jsonLine);

    size_t clientCount() const { return clients_.size(); }

private:
    std::string socketPath_;
    int listenFd_ = -1;
    struct Client {
        int fd = -1;
        std::string inBuf;
    };
    std::vector<Client> clients_;
};

} // namespace pg
