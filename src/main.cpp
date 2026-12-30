#include "app/gateway_app.h"
#include "common/config.h"
#include "reactor/event_loop.h"

#include <csignal>
#include <cstdio>
#include <string>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <unistd.h>

namespace {

void PrintUsage(const char* prog) {
    std::fprintf(stderr, "Usage: %s [-c|--config <path>] [-h|--help]\n", prog);
}

} // namespace

int main(int argc, char** argv) {
    std::string config_path;
    bool show_help = false;
    std::string err;
    if (!gb28181::ParseGatewayCliArgs(argc, argv, config_path, show_help, err)) {
        std::fprintf(stderr, "level=error event=cli_error detail=\"%s\"\n", err.c_str());
        PrintUsage(argv[0]);
        return 2;
    }
    if (show_help) {
        PrintUsage(argv[0]);
        return 0;
    }

    gb28181::GatewayConfig cfg;
    if (!gb28181::LoadConfigFile(config_path, cfg, &err)) {
        std::fprintf(stderr, "level=error event=config_error path=%s detail=\"%s\"\n",
                     config_path.c_str(), err.c_str());
        return 1;
    }

    std::signal(SIGPIPE, SIG_IGN);

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (::sigprocmask(SIG_BLOCK, &mask, nullptr) != 0) {
        std::fprintf(stderr, "level=error event=sigprocmask_failed\n");
        return 1;
    }
    const int sig_fd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sig_fd < 0) {
        std::fprintf(stderr, "level=error event=signalfd_failed\n");
        return 1;
    }

    gb28181::EventLoop loop;
    gb28181::GatewayApp app(loop, cfg);
    if (!app.Start(&err)) {
        std::fprintf(stderr, "level=error event=startup_failed detail=\"%s\"\n", err.c_str());
        ::close(sig_fd);
        return 1;
    }

    if (!loop.AddFd(sig_fd, EPOLLIN, [&](uint32_t) {
            signalfd_siginfo info{};
            while (::read(sig_fd, &info, sizeof(info)) == static_cast<ssize_t>(sizeof(info))) {
                std::fprintf(stderr, "level=info event=signal_received signo=%u\n", info.ssi_signo);
                std::fflush(stderr);
            }
            app.Stop();
            loop.Quit();
        })) {
        std::fprintf(stderr, "level=error event=signalfd_register_failed\n");
        app.Stop();
        ::close(sig_fd);
        return 1;
    }

    loop.Run();

    loop.DelFd(sig_fd);
    ::close(sig_fd);
    app.Stop();
    return 0;
}
