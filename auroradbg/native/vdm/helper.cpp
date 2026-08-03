#include "protocol.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <launch.h>
#include <spawn.h>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>
#include <vector>

namespace {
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

bool arguments_for(const std::string &request, std::vector<std::string> &storage,
                   std::vector<char *> &arguments)
{
    storage = {auroradbg::vdm::kToolPath};
    if (request == "nop") {
        storage.push_back("nop");
    } else if (request == "reboot") {
        storage.push_back("reboot");
    } else {
        return false;
    }
    arguments.clear();
    for (auto &part : storage)
        arguments.push_back(part.data());
    arguments.push_back(nullptr);
    return true;
}

int run_tool(std::vector<char *> &arguments, std::string &output)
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
    const int result = posix_spawn(&child, auroradbg::vdm::kToolPath, &actions, nullptr,
                                   arguments.data(), environment);
    posix_spawn_file_actions_destroy(&actions);
    close(pipes[1]);
    if (result != 0) {
        close(pipes[0]);
        output = std::string("auroradbg-vdm-helper: spawn: ") + std::strerror(result) + "\n";
        return 69;
    }
    char buffer[4096];
    while (output.size() < auroradbg::vdm::kMaxOutputSize) {
        const auto remaining = auroradbg::vdm::kMaxOutputSize - output.size();
        const ssize_t count = read(pipes[0], buffer, std::min(sizeof(buffer), remaining));
        if (count == 0)
            break;
        if (count < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        output.append(buffer, static_cast<std::size_t>(count));
    }
    close(pipes[0]);
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR)
            return 71;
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
    std::vector<std::string> storage;
    std::vector<char *> arguments;
    if (!read_request(fd, request) || !arguments_for(request, storage, arguments)) {
        syslog(LOG_WARNING, "rejected request from uid %u", uid);
        respond(fd, 64, "auroradbg-vdm-helper: request is not allowed\n");
        return;
    }
    syslog(LOG_NOTICE, "uid %u requested %s", uid, request.c_str());
    std::string output;
    const int status = run_tool(arguments, output);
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
