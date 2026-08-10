#include "protocol.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <launch.h>
#include <poll.h>
#include <spawn.h>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>
#include <vector>

namespace {
constexpr auto kChildDeadline = std::chrono::milliseconds(4000);

bool read_request(int fd, std::string &request)
{
    char byte = 0;
    while (request.size() < auroradbg::vdm::kMaxRequestSize) {
        const ssize_t count = read(fd, &byte, 1);
        if (count == 0)
            return !request.empty();
        if (count < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (byte == '\n')
            return true;
        if (byte == '\0' || byte == '\r')
            return false;
        request.push_back(byte);
    }
    return false;
}

bool arguments_for(const std::string &request, const char *&tool_path,
                   std::vector<std::string> &storage, std::vector<char *> &arguments)
{
    tool_path = auroradbg::vdm::kToolPath;
    if (request == "nop") {
        storage = {tool_path, "nop"};
    } else if (request == "reboot") {
        storage = {tool_path, "reboot"};
    } else if (request == "recover-reboot") {
        tool_path = auroradbg::vdm::kRecoveryToolPath;
        storage = {tool_path};
    } else {
        return false;
    }
    arguments.clear();
    for (auto &part : storage)
        arguments.push_back(part.data());
    arguments.push_back(nullptr);
    return true;
}

int run_tool(const char *tool_path, std::vector<char *> &arguments, std::string &output)
{
    int pipes[2];
    if (pipe(pipes) != 0) {
        output = std::string("auroradbg-vdm-helper: pipe: ") + std::strerror(errno) + "\n";
        return 71;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pipes[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipes[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipes[0]);
    posix_spawn_file_actions_addclose(&actions, pipes[1]);
    char path[] = "PATH=/usr/bin:/bin";
    char *environment[] = {path, nullptr};
    pid_t child = 0;
    const int result =
        posix_spawn(&child, tool_path, &actions, nullptr, arguments.data(), environment);
    posix_spawn_file_actions_destroy(&actions);
    close(pipes[1]);
    if (result != 0) {
        close(pipes[0]);
        output = std::string("auroradbg-vdm-helper: spawn: ") + std::strerror(result) + "\n";
        return 69;
    }
    char buffer[4096];
    const int old_flags = fcntl(pipes[0], F_GETFL, 0);
    if (old_flags >= 0)
        fcntl(pipes[0], F_SETFL, old_flags | O_NONBLOCK);
    const auto deadline = std::chrono::steady_clock::now() + kChildDeadline;
    int status = 0;
    bool pipe_open = true;
    for (;;) {
        while (pipe_open) {
            const ssize_t count = read(pipes[0], buffer, sizeof(buffer));
            if (count > 0) {
                const auto available = auroradbg::vdm::kMaxOutputSize - output.size();
                output.append(buffer, std::min(static_cast<std::size_t>(count), available));
                continue;
            }
            if (count == 0) {
                close(pipes[0]);
                pipe_open = false;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                close(pipes[0]);
                pipe_open = false;
            }
            break;
        }

        const pid_t waited = waitpid(child, &status, WNOHANG);
        if (waited == child)
            break;
        if (waited < 0 && errno != EINTR) {
            if (pipe_open)
                close(pipes[0]);
            return 71;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            kill(child, SIGKILL);
            for (unsigned poll_count = 0; poll_count < 25; ++poll_count) {
                const pid_t killed = waitpid(child, &status, WNOHANG);
                if (killed == child || (killed < 0 && errno == ECHILD))
                    break;
                usleep(10000);
            }
            if (pipe_open)
                close(pipes[0]);
            output.append("auroradbg-vdm-helper: child exceeded 4 second deadline\n");
            return 124;
        }

        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int timeout = static_cast<int>(std::min<std::int64_t>(remaining, 50));
        if (pipe_open) {
            pollfd descriptor{pipes[0], POLLIN | POLLHUP, 0};
            if (poll(&descriptor, 1, timeout) < 0 && errno != EINTR) {
                close(pipes[0]);
                pipe_open = false;
            }
        } else {
            usleep(static_cast<useconds_t>(timeout) * 1000);
        }
    }
    if (pipe_open) {
        ssize_t count = 0;
        while ((count = read(pipes[0], buffer, sizeof(buffer))) > 0) {
            const auto available = auroradbg::vdm::kMaxOutputSize - output.size();
            output.append(buffer, std::min(static_cast<std::size_t>(count), available));
        }
        close(pipes[0]);
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 70;
}

bool write_all(int fd, const void *data, std::size_t size)
{
    const auto *bytes = static_cast<const char *>(data);
    while (size) {
        const ssize_t count = write(fd, bytes, size);
        if (count < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        bytes += count;
        size -= static_cast<std::size_t>(count);
    }
    return true;
}

void respond(int fd, int status, const std::string &output)
{
    auroradbg::vdm::ResponseHeader header{
        htonl(auroradbg::vdm::kResponseMagic), htonl(static_cast<std::uint32_t>(status)),
        htonl(static_cast<std::uint32_t>(output.size())),
    };
    write_all(fd, &header, sizeof(header));
    write_all(fd, output.data(), output.size());
}

void handle(int fd)
{
    uid_t uid = 0;
    gid_t gid = 0;
    if (getpeereid(fd, &uid, &gid) != 0) {
        respond(fd, 77, "auroradbg-vdm-helper: cannot identify client\n");
        return;
    }
    std::string request;
    const char *tool_path = nullptr;
    std::vector<std::string> storage;
    std::vector<char *> arguments;
    if (!read_request(fd, request) ||
        !arguments_for(request, tool_path, storage, arguments)) {
        syslog(LOG_WARNING, "rejected request from uid %u", uid);
        respond(fd, 64, "auroradbg-vdm-helper: request is not allowed\n");
        return;
    }
    syslog(LOG_NOTICE, "uid %u requested %s", uid, request.c_str());
    std::string output;
    const int status = run_tool(tool_path, arguments, output);
    respond(fd, status, output);
}
} // namespace

int main()
{
    if (geteuid() != 0) {
        std::fprintf(stderr, "auroradbg-vdm-helper must run as root\n");
        return 77;
    }
    std::signal(SIGPIPE, SIG_IGN);
    openlog("auroradbg-vdm-helper", LOG_PID, LOG_DAEMON);
    int *sockets = nullptr;
    std::size_t count = 0;
    const int result = launch_activate_socket("Listener", &sockets, &count);
    if (result != 0 || count != 1) {
        syslog(LOG_ERR, "expected one launchd socket: %s", std::strerror(result));
        std::free(sockets);
        return 71;
    }
    const int listener = sockets[0];
    std::free(sockets);
    for (;;) {
        const int client = accept(listener, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR)
                continue;
            return 71;
        }
        handle(client);
        close(client);
    }
}
